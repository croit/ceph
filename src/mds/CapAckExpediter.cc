// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * Ceph - scalable distributed file system
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation.  See file COPYING.
 */

#include "CapAckExpediter.h"

#include <string>
#include <unordered_set>

#include "common/ceph_context.h"
#include "common/debug.h"
#include "common/perf_counters.h"
#include "include/msgr.h"
#include "messages/MClientCapRelease.h"
#include "messages/MClientCaps.h"
#include "messages/MClientLease.h"
#include "messages/MClientRequest.h"
#include "messages/MClientSession.h"

#define dout_context cct
#define dout_subsys ceph_subsys_mds
#undef dout_prefix
#define dout_prefix *_dout << "mds.cap_ack_expediter "

enum {
  l_mds_cap_ack_first = 6900,
  l_mds_cap_ack_expedited,
  l_mds_cap_ack_kept_in_order,
  l_mds_cap_ack_renewals_expedited,
  l_mds_cap_ack_last,
};

CapAckExpediter::CapAckExpediter(CephContext *cct) : cct(cct)
{
  PerfCountersBuilder plb(cct, "mds_cap_ack", l_mds_cap_ack_first,
			  l_mds_cap_ack_last);
  plb.add_u64_counter(l_mds_cap_ack_expedited, "expedited",
		      "Revoke answers handled ahead of the client's earlier messages");
  plb.add_u64_counter(l_mds_cap_ack_kept_in_order, "kept_in_order",
		      "Revoke answers left in queue order (all of them while "
		      "mds_cap_revoke_ack_expedite is off)");
  plb.add_u64_counter(l_mds_cap_ack_renewals_expedited, "renewals_expedited",
		      "Session renewals handled ahead of the client's queued messages");
  logger = plb.create_perf_counters();
  cct->get_perfcounters_collection()->add(logger);
}

CapAckExpediter::~CapAckExpediter()
{
  cct->get_perfcounters_collection()->remove(logger);
  delete logger;
}

/*
 * The inodes a client message refers to.  A message must not be handled
 * before an earlier message from the same client that refers to one of
 * them.
 */
void CapAckExpediter::get_inos(const Message &m, std::vector<inodeno_t> &inos)
{
  auto add = [&inos](inodeno_t ino) {
    if (ino)  // an empty path has no inode
      inos.push_back(ino);
  };
  switch (m.get_type()) {
  case CEPH_MSG_CLIENT_CAPS:
    add(static_cast<const MClientCaps&>(m).get_ino());
    break;
  case CEPH_MSG_CLIENT_CAPRELEASE:
    for (const auto &item : static_cast<const MClientCapRelease&>(m).caps)
      add(inodeno_t(item.ino));
    break;
  case CEPH_MSG_CLIENT_REQUEST:
    {
      const auto &req = static_cast<const MClientRequest&>(m);
      add(req.get_filepath().get_ino());
      add(req.get_filepath2().get_ino());
      for (const auto &r : req.releases)
	add(inodeno_t(r.item.ino));
    }
    break;
  case CEPH_MSG_CLIENT_LEASE:
    add(static_cast<const MClientLease&>(m).get_ino());
    break;
  default:
    break;
  }
}

/*
 * A cap update that only reports what the client holds and wants: no dirty
 * metadata, no flush and no snap flush pending.
 */
bool CapAckExpediter::is_plain_update(const Message &m)
{
  if (m.get_type() != CEPH_MSG_CLIENT_CAPS)
    return false;
  const auto &caps = static_cast<const MClientCaps&>(m);
  return caps.get_op() == CEPH_CAP_OP_UPDATE &&
    caps.get_dirty() == 0 &&
    caps.get_client_tid() == 0 &&
    (caps.flags & (MClientCaps::FLAG_SYNC |
		   MClientCaps::FLAG_PENDING_CAPSNAP)) == 0;
}

void CapAckExpediter::preprocess(const ceph::ref_t<Message> &m)
{
  if (!m->get_source().is_client())
    return;
  const ConnectionRef &con = m->get_connection();
  if (!con)
    return;

  if (m->get_type() == CEPH_MSG_CLIENT_SESSION) {
    // A session renewal behind the client's burst lets the client's caps
    // go stale on its side, which blocks all its work until the burst is
    // handled.  The renewal has no order relation to the cap messages, so
    // it is handled next whenever the client has messages queued.
    const auto &session = static_cast<const MClientSession&>(*m);
    if (session.get_op() != CEPH_SESSION_REQUEST_RENEWCAPS || !enabled)
      return;
    bool behind;
    {
      std::lock_guard l(lock);
      auto q = queued.find(con.get());
      behind = q != queued.end() && !q->second.inos.empty();
    }
    if (behind) {
      m->set_priority(CEPH_MSG_PRIO_HIGH);
      logger->inc(l_mds_cap_ack_renewals_expedited);
      ldout(cct, 10) << __func__ << " expediting " << *m << " from client."
		     << m->get_source().num() << dendl;
    }
    return;
  }

  std::vector<inodeno_t> inos;
  get_inos(*m, inos);
  if (inos.empty())
    return;

  const int64_t client = m->get_source().num();
  const bool on = enabled;
  bool expedite = false;
  bool answer = false;
  uint32_t earlier = 0;  // earlier queued messages about the answer's inode
  std::unique_lock l(lock);
  auto q = queued.find(con.get());
  if (m->get_type() == CEPH_MSG_CLIENT_CAPS) {
    const auto &caps = static_cast<const MClientCaps&>(*m);
    const uint64_t ino = caps.get_ino().val;
    auto r = revoking.find(Key{client, ino});
    if (r != revoking.end() &&
	ceph_seq_cmp(caps.get_seq(), r->second) >= 0) {
      // The client has seen the revoke, so this is its answer.  Only the
      // first answer to a revoke is considered.
      revoking.erase(r);
      answer = true;
      if (q != queued.end()) {
	auto it = q->second.inos.find(ino);
	if (it != q->second.inos.end())
	  earlier = it->second;
      }
      if (on && is_plain_update(*m) && earlier == 0)
	expedite = true;
      else
	logger->inc(l_mds_cap_ack_kept_in_order);
    }
  }
  // Count every message, also while disabled, so that enabling the option
  // never undercounts messages that are already queued.
  if (q == queued.end())
    q = queued.emplace(con.get(), ConnQueued{con, {}}).first;
  for (const auto &ino : inos)
    ++q->second.inos[ino.val];
  l.unlock();

  if (expedite) {
    m->set_priority(CEPH_MSG_PRIO_HIGH);
    logger->inc(l_mds_cap_ack_expedited);
    ldout(cct, 10) << __func__ << " expediting " << *m << " from client."
		   << client << dendl;
  } else if (answer && on) {
    ldout(cct, 10) << __func__ << " keeping " << *m << " from client."
		   << client << " in order: "
		   << (earlier ? std::to_string(earlier) +
		       " earlier messages about the inode are queued" :
		       std::string("not a plain update")) << dendl;
  }
}

/*
 * Every message that reaches the dispatcher went through preprocess():
 * the messenger runs ms_fast_preprocess for each message it queues,
 * including locally delivered ones, and the MDS's own retries of a
 * message do not pass through ms_dispatch again.
 */
void CapAckExpediter::dispatched(const ceph::cref_t<Message> &m)
{
  if (!m->get_source().is_client())
    return;
  const ConnectionRef &con = m->get_connection();
  if (!con)
    return;

  std::vector<inodeno_t> inos;
  get_inos(*m, inos);
  if (inos.empty())
    return;

  std::lock_guard l(lock);
  auto q = queued.find(con.get());
  if (q == queued.end())
    return;
  for (const auto &ino : inos) {
    auto it = q->second.inos.find(ino.val);
    if (it == q->second.inos.end())
      continue;
    if (--it->second == 0)
      q->second.inos.erase(it);
  }
  // m still refers to the connection, so this does not free it
  if (q->second.inos.empty())
    queued.erase(q);
}

void CapAckExpediter::revoke_sent(client_t client, inodeno_t ino, ceph_seq_t seq)
{
  std::lock_guard l(lock);
  // keeps the seq of the oldest unanswered revoke
  revoking.emplace(Key{client.v, ino.val}, seq);
}

void CapAckExpediter::retain_revokes(
  const std::vector<std::pair<client_t, inodeno_t>> &still_revoking)
{
  std::unordered_set<Key, KeyHash> keep;
  keep.reserve(still_revoking.size());
  for (const auto &[client, ino] : still_revoking)
    keep.insert(Key{client.v, ino.val});

  std::lock_guard l(lock);
  for (auto it = revoking.begin(); it != revoking.end(); ) {
    if (keep.count(it->first))
      ++it;
    else
      it = revoking.erase(it);
  }
}

void CapAckExpediter::trim_connections()
{
  // released after the lock
  std::vector<ConnectionRef> gone;
  std::lock_guard l(lock);
  for (auto it = queued.begin(); it != queued.end(); ) {
    // Every queued message holds a reference to its connection, and so does
    // the messenger while the connection is open.  If only this map is
    // left, the connection is closed and nothing of it is queued any more.
    // That may take a while: the messenger keeps a closed connection until
    // it next accepts one, and a session keeps its connection until it is
    // closed or the client reconnects.  Until then the entry stays, bounded
    // by the number of closed connections.
    if (it->second.con->get_nref() == 1) {
      ldout(cct, 10) << __func__ << " forgetting " << it->second.inos.size()
		     << " inodes of closed connection " << it->first << dendl;
      gone.push_back(std::move(it->second.con));
      it = queued.erase(it);
    } else {
      ++it;
    }
  }
}

size_t CapAckExpediter::get_num_queued() const
{
  std::lock_guard l(lock);
  size_t n = 0;
  for (const auto &[c, q] : queued)
    n += q.inos.size();
  return n;
}

size_t CapAckExpediter::get_num_connections() const
{
  std::lock_guard l(lock);
  return queued.size();
}

size_t CapAckExpediter::get_num_revoking() const
{
  std::lock_guard l(lock);
  return revoking.size();
}

uint64_t CapAckExpediter::get_num_expedited() const
{
  return logger->get(l_mds_cap_ack_expedited);
}
