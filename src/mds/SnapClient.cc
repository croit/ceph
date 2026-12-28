// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * Ceph - scalable distributed file system
 *
 * Copyright (C) 2004-2006 Sage Weil <sage@newdream.net>
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation.  See file COPYING.
 *
 */

#include <algorithm>

#include "MDSMap.h"
#include "MDSRank.h"
#include "msg/Messenger.h"
#include "messages/MMDSTableRequest.h"
#include "SnapClient.h"

#include "common/config.h"
#include "include/ceph_assert.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_mds
#undef dout_prefix
#define dout_prefix *_dout << "mds." << mds->get_nodeid() << ".snapclient "

using namespace std;

void SnapClient::resend_queries()
{
  if (!waiting_for_version.empty() || !waiting_for_commit.empty() ||
      (!synced && sync_reqid > 0)) {
    version_t want;
    if (!waiting_for_version.empty())
      want = std::max<version_t>(cached_version, waiting_for_version.rbegin()->first);
    else
      want = std::max<version_t>(cached_version, 1);
    refresh(want, NULL);
    if (!synced)
      sync_reqid = last_reqid;
  }
}

void SnapClient::handle_query_result(const cref_t<MMDSTableRequest> &m)
{
  dout(10) << __func__ << " " << *m << dendl;

  char type;
  using ceph::decode;
  auto p = m->bl.cbegin();
  decode(type, p);

  switch (type) {
  case 'U': // uptodate
    ceph_assert(cached_version == m->get_tid());
    break;
  case 'F': // full
    {
      const auto prepared = get_prepared_ops();

      decode(cached_snaps, p);
      decode(cached_pending_update, p);
      decode(cached_pending_destroy, p);

      snapid_t last_created, last_destroyed;
      decode(last_created, p);
      decode(last_destroyed, p);

      if (last_created > cached_last_created)
	cached_last_created = last_created;
      if (last_destroyed > cached_last_destroyed)
	cached_last_destroyed = last_destroyed;

      // We have just started.  Our snaprealms are up to date, and the update of
      // an op up to here may never come.
      if (cached_version == 0)
	last_tid_at_recovery = m->get_tid();

      cached_version = m->get_tid();

      note_unnotified_commits(prepared);

      for (auto it = rolled_back_tids.begin(); it != rolled_back_tids.end(); ) {
	if (cached_pending_update.count(*it) || cached_pending_destroy.count(*it))
	  ++it;
	else
	  it = rolled_back_tids.erase(it);
      }
    }
    break;
  default:
    ceph_abort();
  };

  if (!committing_tids.empty()) {
    for (auto p = committing_tids.begin();
	 p != committing_tids.end() && *p <= cached_version; ) {
      if (cached_pending_update.count(*p)) {
	if (cached_pending_update[*p].snapid > cached_last_created)
	  cached_last_created = cached_pending_update[*p].snapid;
	++p;
      } else if (cached_pending_destroy.count(*p)) {
	if (cached_pending_destroy[*p].second > cached_last_destroyed)
	  cached_last_destroyed = cached_pending_destroy[*p].second;
	++p;
      } else {
	// pending update/destroy have been committed.
	committing_tids.erase(p++);
      }
    }
  }

  kick_commit_waiters();

  if (m->op == TABLESERVER_OP_QUERY_REPLY && m->reqid >= sync_reqid)
    synced = true;

  if (synced && !waiting_for_version.empty()) {
    MDSContext::vec finished;
    while (!waiting_for_version.empty()) {
      auto it = waiting_for_version.begin();
      if (it->first > cached_version)
	break;
      auto& v = it->second;
      finished.insert(finished.end(), v.begin(), v.end());
      waiting_for_version.erase(it);
    }
    if (!finished.empty())
      mds->queue_waiters(finished);
  }
}

void SnapClient::handle_notify_prep(const cref_t<MMDSTableRequest> &m)
{
  dout(10) << __func__ << " " << *m << dendl;
  handle_query_result(m);
  auto ack = make_message<MMDSTableRequest>(table, TABLESERVER_OP_NOTIFY_ACK, 0, m->get_tid());
  mds->send_message(ack, m->get_connection());
}

void SnapClient::note_commit(version_t tid)
{
  dout(10) << __func__ << " tid " << tid << dendl;

  ceph_assert(cached_version == 0 || cached_version >= tid);
  if (cached_version == 0) {
    committing_tids.insert(tid);
  } else if (cached_pending_update.count(tid)) {
    committing_tids.insert(tid);
    if (cached_pending_update[tid].snapid > cached_last_created)
      cached_last_created = cached_pending_update[tid].snapid;
  } else if (cached_pending_destroy.count(tid)) {
    committing_tids.insert(tid);
    if (cached_pending_destroy[tid].second > cached_last_destroyed)
      cached_last_destroyed = cached_pending_destroy[tid].second;
  } else if (cached_version > tid) {
    // no need to record the tid if it has already been committed.
  } else {
    ceph_abort();
  }
}

void SnapClient::notify_commit(version_t tid)
{
  note_commit(tid);
  unnotified_commits.erase(tid);
  kick_commit_waiters();
}

/*
 * Our snaprealms do not have the change yet.  They get it when that rank
 * rejoins.  So whoever waits for the commit has to go on waiting, see
 * handle_cluster_recovery().
 */
void SnapClient::notify_commit_by_resolve(version_t tid)
{
  if (is_pending(tid)) {
    if (auto p = cached_pending_update.find(tid); p != cached_pending_update.end())
      unnotified_commits[tid] = p->second.snapid;
    else if (auto q = cached_pending_destroy.find(tid); q != cached_pending_destroy.end())
      unnotified_commits[tid] = q->second.second;
  }
  note_commit(tid);
}

void SnapClient::notify_rollback(version_t tid)
{
  dout(10) << __func__ << " tid " << tid << dendl;
  rolled_back_tids.insert(tid);
  kick_commit_waiters();
}

void SnapClient::refresh(version_t want, MDSContext *onfinish)
{
  dout(10) << __func__ << " want " << want << dendl;

  ceph_assert(want >= cached_version);
  if (onfinish)
    waiting_for_version[want].push_back(onfinish);

  if (!server_ready)
    return;

  mds_rank_t ts = mds->mdsmap->get_tableserver();
  auto req = make_message<MMDSTableRequest>(table, TABLESERVER_OP_QUERY, ++last_reqid, 0);
  using ceph::encode;
  char op = 'F';
  encode(op, req->bl);
  encode(cached_version, req->bl);
  mds->send_message_mds(req, ts);
}

void SnapClient::sync(MDSContext *onfinish)
{
  dout(10) << __func__ << dendl;

  refresh(std::max<version_t>(cached_version, 1), onfinish);
  synced = false;
  if (server_ready)
    sync_reqid = last_reqid;
  else
    sync_reqid = (last_reqid == ~0ULL) ? 1 : last_reqid + 1;
}

void SnapClient::get_snaps(set<snapid_t>& result) const
{
  ceph_assert(cached_version > 0);
  for (auto& p : cached_snaps)
    result.insert(p.first);

  for (auto tid : committing_tids) {
    auto q = cached_pending_update.find(tid);
    if (q != cached_pending_update.end())
      result.insert(q->second.snapid);

    auto r = cached_pending_destroy.find(tid);
    if (r != cached_pending_destroy.end())
      result.erase(r->second.first);
  }
}

bool SnapClient::is_pending(version_t tid) const
{
  if (unnotified_commits.count(tid)) {
    return true;
  }
  if (committing_tids.count(tid)) {
    return false;
  }
  // Clients cannot know an op of our own before we commit it.
  if (prepared_update.count(tid) || rolled_back_tids.count(tid)) {
    return false;
  }
  return cached_pending_update.count(tid) || cached_pending_destroy.count(tid);
}

version_t SnapClient::get_pending_tid(snapid_t first, snapid_t last) const
{
  version_t tid = 0;
  snapid_t tid_seq = 0;

  /*
   * Do not filter by get_last_seq(): snapids are allocated at prepare, but
   * ops from different ranks can commit in any order, so a snap committed
   * here may have a larger seq than one that is still pending.
   */
  auto consider = [&](version_t t, snapid_t s) {
    if (s < first || s > last || !is_pending(t)) {
      return;
    }
    if (!tid || s < tid_seq) {
      tid = t;
      tid_seq = s;
    }
  };
  for (const auto& [t, info] : cached_pending_update) {
    // a rename (TABLE_OP_UPDATE) carries an existing snapid
    if (cached_snaps.count(info.snapid)) {
      continue;
    }
    consider(t, info.snapid);
  }
  for (const auto& [t, p] : cached_pending_destroy) {
    consider(t, p.second);
  }
  for (const auto& [t, s] : unnotified_commits) {
    consider(t, s);
  }
  return tid;
}

version_t SnapClient::get_pending_create(std::string_view name,
					 inodeno_t atino) const
{
  auto match = [&](const SnapInfo& info) {
    return info.ino == atino ? info.name == name : info.get_long_name() == name;
  };
  for (const auto& [tid, info] : cached_pending_update) {
    if (is_pending(tid) && !cached_snaps.count(info.snapid) && match(info))
      return tid;
  }
  for (const auto& [tid, seq] : unnotified_commits) {
    auto it = cached_snaps.find(seq);
    if (it != cached_snaps.end() && match(it->second))
      return tid;
  }
  return 0;
}

version_t SnapClient::get_pending_create() const
{
  for (const auto& [tid, info] : cached_pending_update) {
    if (is_pending(tid) && !cached_snaps.count(info.snapid))
      return tid;
  }
  return 0;
}

set<snapid_t> SnapClient::get_creating_snaps(snapid_t first, snapid_t last,
					     const std::function<bool(inodeno_t)>& match) const
{
  set<snapid_t> result;
  for (const auto& [tid, info] : cached_pending_update) {
    // a rename (TABLE_OP_UPDATE) carries an existing snapid
    if (info.snapid >= first && info.snapid <= last &&
	!cached_snaps.count(info.snapid) && !rolled_back_tids.count(tid) &&
	match(info.ino))
      result.insert(info.snapid);
  }
  for (const auto& [tid, seq] : unnotified_commits) {
    auto it = cached_snaps.find(seq);
    if (seq >= first && seq <= last &&
	it != cached_snaps.end() && match(it->second.ino))
      result.insert(seq);
  }
  return result;
}

void SnapClient::wait_for_commit(version_t tid, MDSContext *c)
{
  ceph_assert(is_pending(tid));
  auto& waiters = waiting_for_commit[tid];
  if (waiters.empty()) {
    /*
     * The commit normally arrives with MMDSSnapUpdate. A prepare that was
     * rolled back is never committed and stays in the cache until the next
     * refresh, so ask for one. A refresh that shows the op committed does
     * not release the waiters (see note_unnotified_commits()).
     */
    dout(10) << __func__ << " tid " << tid << ", refreshing" << dendl;
    refresh(cached_version, nullptr);
    waiting_since[tid] = ceph::coarse_mono_clock::now();
  }
  waiters.push_back(c);
}

void SnapClient::kick_commit_waiters()
{
  MDSContext::vec finished;
  for (auto it = waiting_for_commit.begin(); it != waiting_for_commit.end(); ) {
    if (is_pending(it->first)) {
      ++it;
      continue;
    }
    dout(10) << __func__ << " tid " << it->first << dendl;
    finished.insert(finished.end(), it->second.begin(), it->second.end());
    waiting_since.erase(it->first);
    it = waiting_for_commit.erase(it);
  }
  if (!finished.empty()) {
    mds->queue_waiters(finished);
  }
}

/*
 * creates/destroys in the cache that this rank has not been notified of
 * committing yet
 */
std::vector<SnapClient::prepared_op_t> SnapClient::get_prepared_ops() const
{
  std::vector<prepared_op_t> ops;
  for (const auto& [tid, info] : cached_pending_update) {
    // a rename (TABLE_OP_UPDATE) carries an existing snapid
    if (!committing_tids.count(tid) && !cached_snaps.count(info.snapid)) {
      ops.push_back({tid, info.snapid, info.snapid, false});
    }
  }
  for (auto it = cached_pending_destroy.begin(); it != cached_pending_destroy.end(); ++it) {
    const auto& [tid, p] = *it;
    // Somebody else is allowed to remove the snap?  Then this one is given up,
    // and it does not say anything about it if the snap is gone.
    bool again = std::any_of(std::next(it), cached_pending_destroy.end(),
			     [&p](const auto& q) { return q.second.first == p.first; });
    if (!committing_tids.count(tid) && !rolled_back_tids.count(tid) && !again) {
      ops.push_back({tid, p.first, p.second, true});
    }
  }
  return ops;
}

/*
 * A refresh drops an op from the pending maps as soon as the snapserver
 * commits it. This rank may not have handled the MMDSSnapUpdate for it
 * yet, so its snaprealms do not have the snap, but get_last_seq() already
 * covers it. Keep such ops in unnotified_commits until notify_commit().
 *
 * An op that left the pending maps without being committed was rolled back.
 * (A create that was committed and then destroyed looks the same, which is
 * fine: the snap is gone either way.)
 */
void SnapClient::note_unnotified_commits(const std::vector<prepared_op_t>& ops)
{
  for (const auto& op : ops) {
    if (cached_pending_update.count(op.tid) ||
	cached_pending_destroy.count(op.tid)) {
      continue;
    }
    const bool have_snap = cached_snaps.count(op.snapid);
    const bool committed = op.destroy ? !have_snap : have_snap;
    dout(10) << __func__ << " tid " << op.tid
	     << (op.destroy ? " destroy " : " create ") << op.snapid
	     << " seq " << op.seq
	     << (committed ? " committed, not notified yet" : " rolled back")
	     << dendl;
    if (committed && op.tid > last_tid_at_recovery) {
      unnotified_commits[op.tid] = op.seq;
    }
  }
}

bool SnapClient::have_all_rejoined(const MDSMap& mdsmap)
{
  std::set<mds_rank_t> ranks;
  mdsmap.get_mds_set(ranks);
  return std::all_of(ranks.begin(), ranks.end(), [&mdsmap](mds_rank_t r) {
    return mdsmap.is_clientreplay_or_active_or_stopping(r);
  });
}

void SnapClient::handle_mds_failure(mds_rank_t who)
{
  MDSTableClient::handle_mds_failure(who);

  version_t tid = last_tid_at_failure;
  if (!cached_pending_update.empty())
    tid = std::max(tid, cached_pending_update.rbegin()->first);
  if (!cached_pending_destroy.empty())
    tid = std::max(tid, cached_pending_destroy.rbegin()->first);
  if (!unnotified_commits.empty())
    tid = std::max(tid, unnotified_commits.rbegin()->first);
  last_tid_at_failure = tid;

  // Whoever waits has to look again, see Server::wait_for_older_snap_ops().
  MDSContext::vec finished;
  for (const auto& [t, waiters] : waiting_for_commit)
    finished.insert(finished.end(), waiters.begin(), waiters.end());
  waiting_for_commit.clear();
  waiting_since.clear();
  if (!finished.empty())
    mds->queue_waiters(finished);
}

void SnapClient::handle_cluster_recovery()
{
  last_tid_at_recovery = std::max(last_tid_at_recovery, last_tid_at_failure);
  dout(10) << __func__ << ", not waiting for the update of ops up to tid "
	   << last_tid_at_recovery << dendl;
  unnotified_commits.erase(unnotified_commits.begin(),
			   unnotified_commits.upper_bound(last_tid_at_recovery));
  kick_commit_waiters();
}

void SnapClient::tick()
{
  if (waiting_for_commit.empty())
    return;

  dout(10) << __func__ << " still waiting for tid "
	   << waiting_for_commit.begin()->first << ", refreshing" << dendl;
  refresh(cached_version, nullptr);

  // If an op is committed, its update must come soon.  Should it get lost for a
  // reason that nobody has thought of, do not let clients wait for ever.
  if (!have_all_rejoined(*mds->mdsmap))
    return;
  auto now = ceph::coarse_mono_clock::now();
  bool give_up = false;
  for (const auto& [tid, since] : waiting_since) {
    if (now - since > std::chrono::minutes(2) && unnotified_commits.erase(tid)) {
      mds->clog->warn() << "no update for snapshot table op " << tid
			<< " within two minutes, not waiting for it any more";
      give_up = true;
    }
  }
  if (give_up)
    kick_commit_waiters();
}

set<snapid_t> SnapClient::filter(const set<snapid_t>& snaps) const
{
  ceph_assert(cached_version > 0);
  if (snaps.empty())
    return snaps;

  set<snapid_t> result;

  for (auto p : snaps) {
    if (cached_snaps.count(p))
      result.insert(p);
  }

  for (auto tid : committing_tids) {
    auto q = cached_pending_update.find(tid);
    if (q != cached_pending_update.end()) {
      if (snaps.count(q->second.snapid))
	result.insert(q->second.snapid);
    }

    auto r = cached_pending_destroy.find(tid);
    if (r != cached_pending_destroy.end())
      result.erase(r->second.first);
  }

  dout(10) << __func__ << " " << snaps << " -> " << result <<  dendl;
  return result;
}

const SnapInfo* SnapClient::get_snap_info(snapid_t snapid) const
{
  ceph_assert(cached_version > 0);

  const SnapInfo* result = NULL;
  auto it = cached_snaps.find(snapid);
  if (it != cached_snaps.end())
    result = &it->second;

  for (auto tid : committing_tids) {
    auto q = cached_pending_update.find(tid);
    if (q != cached_pending_update.end() && q->second.snapid == snapid) {
      result = &q->second;
      break;
    }

    auto r = cached_pending_destroy.find(tid);
    if (r != cached_pending_destroy.end() && r->second.first == snapid) {
      result = NULL;
      break;
    }
  }

  dout(10) << __func__ << " snapid " << snapid << " -> " << result <<  dendl;
  return result;
}

void SnapClient::get_snap_infos(map<snapid_t, const SnapInfo*>& infomap,
			        const set<snapid_t>& snaps) const
{
  ceph_assert(cached_version > 0);

  if (snaps.empty())
    return;

  map<snapid_t, const SnapInfo*> result;
  for (auto p : snaps) {
    auto it = cached_snaps.find(p);
    if (it != cached_snaps.end())
      result[p] = &it->second;
  }

  for (auto tid : committing_tids) {
    auto q = cached_pending_update.find(tid);
    if (q != cached_pending_update.end()) {
      if (snaps.count(q->second.snapid))
	result[q->second.snapid] = &q->second;
    }

    auto r = cached_pending_destroy.find(tid);
    if (r != cached_pending_destroy.end())
      result.erase(r->second.first);
  }

  infomap.insert(result.begin(), result.end());
}

int SnapClient::dump_cache(Formatter *f) const
{
  if (!is_synced()) {
    dout(5) << "dump_cache: not synced" << dendl;
    return -CEPHFS_EINVAL;
  }

  map<snapid_t, const SnapInfo*> snaps;
  for (auto& p : cached_snaps)
    snaps[p.first] = &p.second;

  for (auto tid : committing_tids) {
    auto q = cached_pending_update.find(tid);
    if (q != cached_pending_update.end())
      snaps[q->second.snapid] = &q->second;

    auto r = cached_pending_destroy.find(tid);
    if (r != cached_pending_destroy.end())
      snaps.erase(r->second.first);
  }

  f->open_object_section("snapclient");

  f->dump_int("last_created", get_last_created());
  f->dump_int("last_destroyed", get_last_destroyed());

  f->open_array_section("snaps");
  for (auto p : snaps) {
    f->open_object_section("snap");
    p.second->dump(f);
    f->close_section();
  }
  f->close_section();

  f->close_section();

  return 0;
}
