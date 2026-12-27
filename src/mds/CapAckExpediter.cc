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

#include <sys/stat.h>

#include <algorithm>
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
  l_mds_cap_ack_flushes_expedited,
  l_mds_cap_ack_releases_expedited,
  l_mds_cap_ack_releases_kept,
  l_mds_cap_ack_request_releases_expedited,
  l_mds_cap_ack_lease_answers_expedited,
  l_mds_cap_ack_lease_answers_kept,
  l_mds_cap_ack_queued_inodes,
  l_mds_cap_ack_revokes,
  l_mds_cap_ack_last,
};

CapAckExpediter::CapAckExpediter(CephContext *cct) : cct(cct)
{
  PerfCountersBuilder plb(cct, "mds_cap_ack", l_mds_cap_ack_first,
			  l_mds_cap_ack_last);
  plb.add_u64_counter(l_mds_cap_ack_expedited, "expedited",
		      "Revoke answers handled ahead of the client's earlier "
		      "messages (with the extended rules also other updates "
		      "about the inode)");
  plb.add_u64_counter(l_mds_cap_ack_kept_in_order, "kept_in_order",
		      "Revoke answers left in queue order when they arrived "
		      "(all of them while mds_cap_revoke_ack_expedite is off)");
  plb.add_u64_counter(l_mds_cap_ack_renewals_expedited, "renewals_expedited",
		      "Session renewals handled ahead of the client's queued messages");
  // the extended rules
  plb.add_u64_counter(l_mds_cap_ack_flushes_expedited, "flushes_expedited",
		      "Of the expedited ones, those that flush metadata");
  plb.add_u64_counter(l_mds_cap_ack_releases_expedited,
		      "cap_releases_expedited",
		      "Batched cap releases that answered a revoke, handled "
		      "ahead of the client's earlier messages");
  plb.add_u64_counter(l_mds_cap_ack_releases_kept,
		      "cap_releases_kept_in_order",
		      "Batched cap releases that answered a revoke, left in "
		      "queue order when they arrived");
  plb.add_u64_counter(l_mds_cap_ack_request_releases_expedited,
		      "request_releases_expedited",
		      "Cap releases embedded in requests, handled ahead of "
		      "the client's earlier messages");
  plb.add_u64_counter(l_mds_cap_ack_lease_answers_expedited,
		      "lease_answers_expedited",
		      "Answers to dentry lease revokes handled ahead of the "
		      "client's earlier messages");
  plb.add_u64_counter(l_mds_cap_ack_lease_answers_kept,
		      "lease_answers_kept_in_order",
		      "Answers to dentry lease revokes left in queue order");
  plb.add_u64(l_mds_cap_ack_queued_inodes, "queued_inodes",
	      "Inodes that queued client messages refer to, per connection");
  plb.add_u64(l_mds_cap_ack_revokes, "revokes",
	      "Cap revokes on record that are not answered yet");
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
    const bool renewal = enabled &&
      session.get_op() == CEPH_SESSION_REQUEST_RENEWCAPS;
    const bool ext = may_be_extended();
    if (!renewal && !ext)
      return;
    bool behind = false;
    {
      ConnQueued old;  // released after the lock
      std::lock_guard l(lock);
      auto q = queued.find(con.get());
      if (q != queued.end()) {
	auto &c = q->second;
	// after a reset by the peer, the first message opens the session
	if (ext)
	  check_peer_reset(c, m->get_seq(), old);
	behind = !c.inos.empty() || (c.queue && !c.queue->empty());
      }
    }
    if (renewal && behind) {
      m->set_priority(CEPH_MSG_PRIO_HIGH);
      logger->inc(l_mds_cap_ack_renewals_expedited);
      ldout(cct, 10) << __func__ << " expediting " << *m << " from client."
		     << m->get_source().num() << dendl;
    }
    return;
  }

  if (may_be_extended() && preprocess_extended(m))
    return;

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
    q = queued.emplace(con.get(), ConnQueued{con, client}).first;
  for (const auto &ino : inos)
    ++q->second.inos[ino.val];
  // For the extended rules, in case they are switched on.  They must not take
  // a lower sequence number for a reset by the peer then, and forget the
  // counts.
  q->second.osd_epoch_barrier = std::max(q->second.osd_epoch_barrier,
					 get_osd_epoch_barrier(*m));
  q->second.last_seq = 0;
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
bool CapAckExpediter::dispatched(const ceph::cref_t<Message> &m)
{
  if (!m->get_source().is_client() || !is_queue_message(*m))
    return false;
  const ConnectionRef &con = m->get_connection();
  if (!con)
    return false;

  const bool handled = was_handled_early(*m);
  std::vector<inodeno_t> inos;
  get_inos(*m, inos);

  std::lock_guard l(lock);
  auto q = queued.find(con.get());
  if (q == queued.end())
    return handled;
  auto &c = q->second;
  // The inodes that something else in the lists may have been waiting for.
  std::vector<uint64_t> next;
  if (!c.queue || !remove_listed(*c.queue, m, next)) {
    // only counted
    for (const auto &ino : inos) {
      auto it = c.inos.find(ino.val);
      if (it == c.inos.end() || --it->second > 0)
	continue;
      c.inos.erase(it);
      if (c.queue)
	next.push_back(ino.val);
    }
  }
  if (c.queue && c.queue->empty()) {
    queue_is_gone(c);
    c.queue.reset();
  }
  if (c.inos.empty() && !c.queue) {
    // m still refers to the connection, so this does not free it
    queued.erase(q);
  } else if (c.queue && enabled && extended) {
    for (auto ino : next)
      note_early(c, ino);
  }
  return handled;
}

void CapAckExpediter::revoke_sent(client_t client, inodeno_t ino, ceph_seq_t seq)
{
  std::lock_guard l(lock);
  // keeps the seq of the oldest unanswered revoke
  revoking.emplace(Key{client.v, ino.val}, seq);

  if (!enabled || !extended)
    return;
  // What the client has queued about the inode already may be the answer,
  // or something that the answer will have to follow.
  auto cc = client_con.find(client.v);
  if (cc == client_con.end())
    return;
  auto q = queued.find(cc->second);
  if (q != queued.end() && q->second.queue)
    note_early(q->second, ino.val);
}

void CapAckExpediter::revoke_done(client_t client, inodeno_t ino)
{
  // With the basic rules, the first answer has done this.
  if (!enabled || !extended)
    return;
  std::lock_guard l(lock);
  revoking.erase(Key{client.v, ino.val});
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
  std::vector<ConnQueued> gone;
  std::lock_guard l(lock);
  size_t inodes = 0;
  for (auto it = queued.begin(); it != queued.end(); ) {
    // Every queued message holds a reference to its connection, and so does
    // the messenger while the connection is open.  If only this map is
    // left, the connection is closed and nothing of it is queued any more.
    // That may take a while: the messenger collects some closed connections
    // before it frees them, and a session keeps its connection until it is
    // closed or the client reconnects.  Until then the entry stays, bounded
    // by the number of closed connections.
    //
    // The messages in a Queue refer to the connection, too.
    auto &c = it->second;
    const size_t num_inos = c.inos.size() +
      (c.queue ? c.queue->inos.size() : 0);
    if (size_t(c.con->get_nref()) == 1 + (c.queue ? c.queue->held : 0)) {
      ldout(cct, 10) << __func__ << " forgetting " << num_inos
		     << " inodes of closed connection " << it->first << dendl;
      gone.emplace_back();
      it = forget(it, gone.back());
    } else {
      inodes += num_inos;
      ++it;
    }
  }
  logger->set(l_mds_cap_ack_queued_inodes, inodes);
  logger->set(l_mds_cap_ack_revokes, revoking.size());
}

size_t CapAckExpediter::get_num_queued() const
{
  std::lock_guard l(lock);
  size_t n = 0;
  for (const auto &[c, q] : queued)
    n += q.inos.size() + (q.queue ? q.queue->inos.size() : 0);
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

/*
 * The extended rules
 */

bool CapAckExpediter::was_handled_early(const Message &m)
{
  return m.get_type() == CEPH_MSG_CLIENT_CAPS &&
    static_cast<const MClientCaps&>(m).handled_early;
}

bool CapAckExpediter::moved_ahead(const Message &m)
{
  return overtakes(m) || was_handled_early(m);
}

bool CapAckExpediter::is_early_update(const MClientCaps &caps)
{
  // op FLUSH: for an fsync(), or a flush that is sent again after a cap import
  if (caps.get_op() != CEPH_CAP_OP_UPDATE && caps.get_op() != CEPH_CAP_OP_FLUSH)
    return false;
  if (caps.flags & MClientCaps::FLAG_PENDING_CAPSNAP)
    return false;
  // file lock state; sent only when a client reconnects
  if (caps.flockbl.length())
    return false;
  // An async create or unlink may have left the queue and not be finished
  // yet.  It sets the times of the directory, too.
  if (caps.get_dirty() && S_ISDIR(caps.head.mode) &&
      (caps.get_caps() & CEPH_CAP_ANY_DIR_OPS))
    return false;
  return true;
}

/*
 * Whether m may be the last flush of a sync().  (An fsync() waits only for its
 * own flush.)
 */
bool CapAckExpediter::is_sync_update(const Message &m)
{
  if (m.get_type() != CEPH_MSG_CLIENT_CAPS)
    return false;
  const auto &caps = static_cast<const MClientCaps&>(m);
  return caps.get_op() == CEPH_CAP_OP_UPDATE &&
    (caps.flags & MClientCaps::FLAG_SYNC);
}

template<typename F>
void CapAckExpediter::for_each_ref(const Message &m, F &&f)
{
  auto call = [&f](inodeno_t ino, Ref ref, uint32_t index = 0) {
    if (ino)  // an empty path has no inode
      f(ino.val, ref, index);
  };
  switch (m.get_type()) {
  case CEPH_MSG_CLIENT_CAPS:
    {
      const auto &caps = static_cast<const MClientCaps&>(m);
      call(caps.get_ino(), is_early_update(caps) ? Ref::UPDATE : Ref::OTHER);
    }
    break;
  case CEPH_MSG_CLIENT_CAPRELEASE:
    {
      uint32_t index = 0;
      for (const auto &item : static_cast<const MClientCapRelease&>(m).caps)
	call(inodeno_t(item.ino), Ref::RELEASE, index++);
    }
    break;
  case CEPH_MSG_CLIENT_REQUEST:
    {
      const auto &req = static_cast<const MClientRequest&>(m);
      // The MDS handles the releases first.  It ignores those of a request
      // that is replayed.
      const bool wait = req.is_async() || req.is_replay();
      uint32_t index = 0;
      for (const auto &r : req.releases) {
	call(inodeno_t(r.item.ino),
	     wait || index >= MClientRequest::MAX_HANDLED_RELEASES ?
	     Ref::OTHER : Ref::REQUEST_RELEASE, index);
	++index;
      }
      if (req.may_write()) {
	const Ref ref = req.is_async() ? Ref::OTHER : Ref::WRITE_PATH;
	call(req.get_filepath().get_ino(), ref);
	call(req.get_filepath2().get_ino(), ref);
      }
    }
    break;
  }
}

/*
 * A client's answer to a dentry lease revoke: the kernel client sends
 * CEPH_MDS_LEASE_REVOKE_ACK, the userspace client CEPH_MDS_LEASE_RELEASE.
 * Locker::handle_client_lease() handles both the same way.
 */
bool CapAckExpediter::is_lease_answer(const Message &m)
{
  if (m.get_type() != CEPH_MSG_CLIENT_LEASE)
    return false;
  const int action = static_cast<const MClientLease&>(m).get_action();
  return action == CEPH_MDS_LEASE_REVOKE_ACK ||
    action == CEPH_MDS_LEASE_RELEASE;
}

/*
 * Identifies a dentry.  Two dentries may get the same key; that only keeps
 * an answer in queue order.
 */
uint64_t CapAckExpediter::dentry_key(inodeno_t dir, std::string_view dname)
{
  return (std::hash<uint64_t>()(dir.val) * 0x9e3779b97f4a7c15ULL) ^
    std::hash<std::string_view>()(dname);
}

epoch_t CapAckExpediter::get_osd_epoch_barrier(const Message &m)
{
  switch (m.get_type()) {
  case CEPH_MSG_CLIENT_CAPS:
    return static_cast<const MClientCaps&>(m).osd_epoch_barrier;
  case CEPH_MSG_CLIENT_CAPRELEASE:
    return static_cast<const MClientCapRelease&>(m).osd_epoch_barrier;
  default:
    return 0;
  }
}

/*
 * The messages that get_inos() and for_each_ref() know.
 */
bool CapAckExpediter::is_queue_message(const Message &m)
{
  switch (m.get_type()) {
  case CEPH_MSG_CLIENT_CAPS:
  case CEPH_MSG_CLIENT_CAPRELEASE:
  case CEPH_MSG_CLIENT_REQUEST:
  case CEPH_MSG_CLIENT_LEASE:
    return true;
  default:
    return false;
  }
}

/*
 * If the sequence numbers of a connection start again, the peer has reset its
 * session, and the messenger has dropped what was queued.
 * old: gets what was recorded, to be released after the lock
 */
void CapAckExpediter::check_peer_reset(ConnQueued &c, uint64_t seq,
				       ConnQueued &old)
{
  if (seq > 0 && seq <= c.last_seq) {
    // The dispatch thread may still have one of those messages.  As long as
    // there is a Queue, it is not taken for one that arrived later.
    add_queue(c);
    old.queue = std::exchange(c.queue, std::make_unique<Queue>());
    old.inos.swap(c.inos);
  }
  c.last_seq = seq;
}

void CapAckExpediter::add_queue(ConnQueued &c)
{
  if (c.queue)
    return;
  c.queue = std::make_unique<Queue>();
  ++num_described;
  client_con[c.client] = c.con.get();
}

/*
 * preprocess() for a connection that the extended rules apply to, or did when
 * something that is still queued arrived.  Returns false for others.
 */
bool CapAckExpediter::preprocess_extended(const ceph::ref_t<Message> &m)
{
  if (!is_queue_message(*m))
    return false;
  const ConnectionRef &con = m->get_connection();
  const int64_t client = m->get_source().num();
  const bool ext = enabled && extended;
  bool expedite = false;
  // answers of this message that stay in the queue for now
  int kept = 0;
  ConnQueued old;  // released after the lock
  std::unique_lock l(lock);
  auto q = queued.find(con.get());
  if (!ext && (q == queued.end() || !q->second.queue))
    return false;
  if (q == queued.end())
    q = queued.emplace(con.get(), ConnQueued{con, client}).first;
  auto &c = q->second;
  add_queue(c);
  check_peer_reset(c, m->get_seq(), old);
  c.osd_epoch_barrier = std::max(c.osd_epoch_barrier,
				 get_osd_epoch_barrier(*m));
  auto &d = *c.queue;
  // whether there is anything of this client to overtake
  const bool behind = !d.empty() || !c.inos.empty();
  if (d.empty())
    d.first_seq = m->get_seq();
  bool held = false;
  for_each_ref(*m, [&](uint64_t ino, Ref ref, uint32_t index) {
    auto &list = d.inos[ino];
    if (list.more == 0 && list.entries.size() < max_entries) {
      list.entries.push_back(Entry{m, index, ref});
      held = true;
    } else {
      ++list.more;
    }
  });
  if (held)
    ++d.held;

  switch (m->get_type()) {
  case CEPH_MSG_CLIENT_CAPS:
    {
      const auto &caps = static_cast<const MClientCaps&>(*m);
      const uint64_t ino = caps.get_ino().val;
      auto r = revoking.find(Key{client, ino});
      if (r == revoking.end())
	break;
      const bool answer = ceph_seq_cmp(caps.get_seq(), r->second) >= 0;
      if (!ext) {
	// the basic rules
	if (answer) {
	  revoking.erase(r);
	  const auto &list = d.inos[ino];
	  expedite = enabled && is_plain_update(*m) && !c.inos.count(ino) &&
	    list.entries.size() == 1 && list.more == 0;
	  kept = !expedite;
	}
      } else if (!behind) {
	// Next on its connection.  As with the basic rules, a plain answer
	// goes ahead of what other clients have queued.  A flush does not, so
	// that it trims the session's completed flushes.
	expedite = answer && is_plain_update(*m);
      } else {
	const Entry *next = is_urgent(c, ino) ?
	  next_entry(d.inos[ino]) : nullptr;
	if (next && next->m == m && !is_sync_update(caps))
	  expedite = true;
	else
	  kept = !note_early(c, ino) && answer;
      }
    }
    break;
  case CEPH_MSG_CLIENT_CAPRELEASE:
    if (!ext || !behind || revoking.empty())
      break;
    for (const auto &item : static_cast<const MClientCapRelease&>(*m).caps) {
      if (revoking.count(Key{client, item.ino}))
	kept += !note_early(c, item.ino);
    }
    break;
  case CEPH_MSG_CLIENT_REQUEST:
    for (const auto &r : static_cast<const MClientRequest&>(*m).releases) {
      if (!r.dname.empty())
	++d.lease_releases[dentry_key(inodeno_t(r.item.ino), r.dname)];
      // The userspace client sends no other answer if this has given up all
      // that was revoked.
      if (ext && behind)
	note_early(c, r.item.ino);
    }
    break;
  case CEPH_MSG_CLIENT_LEASE:
    if (ext && behind && is_lease_answer(*m)) {
      // the counts have the directory of a dentry that is released
      const auto &lease = static_cast<const MClientLease&>(*m);
      expedite = !c.inos.count(lease.get_ino().val) &&
	!d.lease_releases.count(dentry_key(lease.get_ino(), lease.dname));
      kept = !expedite;
    }
    break;
  }
  // The dispatch thread may handle the message as soon as the lock is free.
  if (expedite)
    m->set_priority(CEPH_MSG_PRIO_HIGH);
  d.msgs[overtakes(*m) ? 0 : 1].push_back(m.get());
  l.unlock();

  const bool lease = m->get_type() == CEPH_MSG_CLIENT_LEASE;
  if (expedite) {
    logger->inc(lease ? l_mds_cap_ack_lease_answers_expedited :
		l_mds_cap_ack_expedited);
    if (!lease && !is_plain_update(*m))
      logger->inc(l_mds_cap_ack_flushes_expedited);
    ldout(cct, 10) << __func__ << " expediting " << *m << " from client."
		   << client << dendl;
  } else if (kept > 0) {
    logger->inc(lease ? l_mds_cap_ack_lease_answers_kept :
		m->get_type() == CEPH_MSG_CLIENT_CAPRELEASE ?
		l_mds_cap_ack_releases_kept : l_mds_cap_ack_kept_in_order,
		kept);
    ldout(cct, 10) << __func__ << " keeping " << *m << " from client."
		   << client << " in order" << dendl;
  }
  return true;
}

/*
 * Remove a message that is dispatched from the lists.  Returns false if it is
 * not there: it was queued before the extended rules applied, or before the
 * peer reset its session.  next: the inodes that something else is queued
 * about.
 */
bool CapAckExpediter::remove_listed(Queue &d, const ceph::cref_t<Message> &m,
				    std::vector<uint64_t> &next)
{
  // Do not search for what was queued before the first one in the lists.
  // That can be many messages.
  if (m->get_seq() < d.first_seq)
    return false;
  auto &msgs = d.msgs[overtakes(*m) ? 0 : 1];
  // nearly always the first one
  auto pos = std::find(msgs.begin(), msgs.end(), m.get());
  if (pos == msgs.end())
    return false;
  msgs.erase(pos);

  bool held = false;
  for_each_ref(*m, [&](uint64_t ino, Ref, uint32_t) {
    auto it = d.inos.find(ino);
    if (it == d.inos.end())
      return;
    auto &list = it->second;
    auto e = std::find_if(list.entries.begin(), list.entries.end(),
			  [&m](const Entry &e) { return e.m == m; });
    if (e != list.entries.end()) {
      list.entries.erase(e);
      held = true;
    } else if (list.more > 0) {
      --list.more;
    }
    if (list.entries.empty() && list.more == 0)
      d.inos.erase(it);
    else
      next.push_back(ino);
  });
  if (held)
    --d.held;

  if (m->get_type() == CEPH_MSG_CLIENT_REQUEST) {
    for (const auto &r : static_cast<const MClientRequest&>(*m).releases) {
      if (r.dname.empty())
	continue;
      auto it = d.lease_releases.find(dentry_key(inodeno_t(r.item.ino),
						 r.dname));
      if (it != d.lease_releases.end() && --it->second == 0)
	d.lease_releases.erase(it);
    }
  }
  return true;
}

/*
 * Whether m gets ahead of messages with the default priority.
 */
bool CapAckExpediter::overtakes(const Message &m)
{
  return m.get_priority() > CEPH_MSG_PRIO_DEFAULT;
}

/*
 * Whether what the client has queued about the inode is handled early: it has a
 * revoke to answer for it, and nothing about it was queued before the extended
 * rules applied.
 */
bool CapAckExpediter::is_urgent(const ConnQueued &c, uint64_t ino) const
{
  return !c.inos.count(ino) && revoking.count(Key{c.client, ino});
}

/*
 * What can be handled now of what is queued about an inode: the first entry
 * that is left, unless it has to wait for its turn in the queue.  all: whether
 * nothing behind it has to wait, either.
 */
CapAckExpediter::Entry *CapAckExpediter::next_entry(InoList &list, bool *all)
{
  Entry *next = nullptr;
  bool behind_write_path = false;
  if (all)
    *all = false;
  for (auto &e : list.entries) {
    if (e.ref == Ref::WRITE_PATH) {
      behind_write_path = true;
      continue;
    }
    if (e.done)
      continue;
    if (e.ref == Ref::OTHER || (e.ref == Ref::RELEASE && behind_write_path))
      return next;
    if (!next)
      next = &e;
    if (!all)
      return next;
  }
  if (all)
    *all = list.more == 0;
  return next;
}

/*
 * Let next_early() look at the inode if something about it can be handled now.
 * Returns whether that is all that is queued about it.
 */
bool CapAckExpediter::note_early(ConnQueued &c, uint64_t ino)
{
  auto it = c.queue->inos.find(ino);
  if (it == c.queue->inos.end() || !is_urgent(c, ino))
    return false;
  auto &list = it->second;
  bool all;
  if (next_entry(list, &all) && !list.noted) {
    list.noted = true;
    early.push_back(Noted{c.con.get(), ino});
    num_early = early.size();
  }
  return all;
}

bool CapAckExpediter::next_early(EarlyItem &item)
{
  // released without the lock
  item.m.reset();
  std::lock_guard l(lock);
  while (!early.empty()) {
    const Noted n = early.front();
    auto q = queued.find(n.con);
    if (q != queued.end() && q->second.queue) {
      auto &d = *q->second.queue;
      auto it = d.inos.find(n.ino);
      if (it != d.inos.end()) {
	Entry *e = is_urgent(q->second, n.ino) ?
	  next_entry(it->second) : nullptr;
	if (e) {
	  handle_entry(q->second, *e, item);
	  ldout(cct, 10) << __func__ << " " << *item.m << " from client."
			 << item.client << " for " << inodeno_t(n.ino) << dendl;
	  return true;
	}
	it->second.noted = false;
      }
    }
    early.pop_front();
    num_early = early.size();
  }
  return false;
}

void CapAckExpediter::handle_entry(ConnQueued &c, Entry &e, EarlyItem &item)
{
  e.done = true;
  item.client = client_t(c.client);
  item.m = e.m;
  item.index = e.index;
  item.osd_epoch_barrier = c.osd_epoch_barrier;
  switch (e.ref) {
  case Ref::UPDATE:
    item.kind = EarlyItem::UPDATE;
    static_cast<const MClientCaps&>(*e.m).handled_early = true;
    if (overtakes(*e.m))
      break;  // counted when it arrived
    logger->inc(l_mds_cap_ack_expedited);
    if (!is_plain_update(*e.m))
      logger->inc(l_mds_cap_ack_flushes_expedited);
    break;
  case Ref::RELEASE:
    item.kind = EarlyItem::RELEASE;
    logger->inc(l_mds_cap_ack_releases_expedited);
    break;
  default:
    item.kind = EarlyItem::REQUEST_RELEASE;
    static_cast<const MClientRequest&>(*e.m).mark_release_handled(e.index);
    logger->inc(l_mds_cap_ack_request_releases_expedited);
  }
}

void CapAckExpediter::queue_is_gone(const ConnQueued &c)
{
  --num_described;
  auto cc = client_con.find(c.client);
  if (cc != client_con.end() && cc->second == c.con.get())
    client_con.erase(cc);
}

/*
 * old: gets what was recorded, to be released after the lock
 */
CapAckExpediter::queued_map::iterator
CapAckExpediter::forget(queued_map::iterator q, ConnQueued &old)
{
  if (q->second.queue)
    queue_is_gone(q->second);
  old = std::move(q->second);
  return queued.erase(q);
}

void CapAckExpediter::connection_closed(const Connection *con)
{
  ConnQueued old;  // released after the lock
  std::lock_guard l(lock);
  auto q = queued.find(con);
  if (q != queued.end())
    forget(q, old);
}
