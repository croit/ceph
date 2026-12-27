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

#ifndef CEPH_MDS_CAPACKEXPEDITER_H
#define CEPH_MDS_CAPACKEXPEDITER_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/ceph_mutex.h"
#include "include/fs_types.h"
#include "include/msgr.h"
#include "include/types.h"
#include "msg/Connection.h"
#include "msg/Message.h"

class CephContext;
class MClientCaps;
class PerfCounters;

/*
 * Lets the MDS handle a client's answer to a cap revoke ahead of the
 * client's earlier queued messages.
 *
 * The messenger queues the messages of a connection in order, and the MDS
 * handles them one at a time.  When a client sends a burst of cap messages
 * (for example when it drops caps on many files at once), its answer to a
 * revoke waits behind the burst, and so does every request of other clients
 * that needs the revoked caps.
 *
 * The messenger calls preprocess() for each message before queueing it.  A
 * cap message is moved ahead (its priority is raised) if
 *  - the MDS has an unanswered revoke for that client and inode, and the
 *    message's seq shows that the client has seen it,
 *  - it is a plain update: no dirty metadata, no flush, no snap flush, and
 *  - no earlier message on the same connection that refers to the same
 *    inode is still queued.
 * So the order of a client's messages about the same inode never changes;
 * only messages about other inodes are overtaken, and the cap state is
 * kept per inode.  The messenger only keeps the order of the messages of
 * one connection, so the queued messages are counted per connection.
 *
 * Two records are kept per session, not per inode: the completed flushes
 * and the completed requests.  A cap message says which flushes the client
 * still waits for, a renewal which requests, and the MDS forgets the
 * completed ones below that.  An overtaken message can be a second copy of
 * a flush that is complete by now (a client sends its pending flushes again
 * after a cap import), and it is only recognized while its tid is still
 * recorded.  So a message that was moved ahead does not trim these records
 * (see moved_ahead()); the next message in order does.
 *
 * An answer can only be moved ahead once the messenger has read it from
 * the socket.  A client whose queued messages exceed
 * ms_dispatch_throttle_bytes is not read further until they drain, so a
 * burst that large still delays the answer.
 *
 * A session renewal (CEPH_SESSION_REQUEST_RENEWCAPS) is moved ahead too
 * while the client has messages queued: without its reply the client
 * treats all its caps as stale after mds_session_timeout and stops its
 * own work until the burst is handled.  The renewal has no order relation
 * to cap messages, and the MDS considers the caps valid throughout.
 *
 * Only cap messages and renewals are moved ahead.  Other clients still
 * wait for the burst when the answer flushes dirty metadata (it stays in order on
 * purpose), when the client already gave the cap back inside a queued
 * request or a batched cap release (there is no separate answer; the MDS
 * waits for that message), and for a dentry lease release (bounded by the
 * lease duration).
 *
 * Extended rules (mds_cap_revoke_ack_expedite_extended)
 *
 * The requests of other clients queue up behind whichever revoke is
 * answered last.  So a burst still delays them if some of the client's
 * answers are among the cases that the rules above leave in the queue.  The
 * extended rules cover most of these cases as well.  They follow one
 * principle: the messages of a client about one inode are handled in their
 * order, but while the MDS waits for the client's answer to a revoke for
 * that inode, they are handled before the client's messages about other
 * inodes.
 *
 * For that, what a connection has queued is listed per inode, in the order
 * of arrival.
 *  - If an update arrives that can be handled now, because nothing about the
 *    inode has to go before it, its priority is raised.  Like that it leaves
 *    the messenger's queue at once, and no longer counts against
 *    ms_dispatch_throttle_bytes.  That matters: if the queue is full, the
 *    messenger reads nothing more, not even the answer that another client
 *    waits for.
 *  - Before each message, the dispatch thread handles what else is in the
 *    list, one after the other, up to the first entry that has to wait for its
 *    turn in the queue (next_early()).  It looks at the list when the MDS
 *    sends the revoke, when a message about the inode arrives, and when one
 *    was dispatched.
 * If nothing of the client is queued when a message arrives, there is nothing
 * to overtake.  Then only a plain answer goes ahead of what other clients have
 * queued, as with the basic rules.  What was handled early is still queued
 * until its turn comes.
 *
 * The MDS cannot tell which answers are urgent.  Often no request waits for
 * the lock, but a client waits for a cap that it wants, to write for example.
 *
 * What can be handled early:
 *  - A cap update, whether it only reports caps or also flushes dirty
 *    metadata, and whether the client sent it as the answer, before it saw
 *    the revoke, or after an answer that was partial.  The MDS skips the
 *    message when its turn in the queue comes.
 *    An update with the sync flag makes the MDS flush its journal.  If it is
 *    the last one of a sync(), that has to include the client's flushes of
 *    other inodes before it.  So it keeps its priority, and the MDS flushes
 *    the journal again when it has its turn.  The kernel client sets the flag
 *    without a sync(), too.
 *  - A cap release in a batch.  A client that has dropped the inode gives
 *    the cap back this way.  The dispatch thread handles the one release, and
 *    all of the message when its turn comes.  That the release is handled
 *    twice does no harm: it removes the cap that it names if the client had
 *    seen everything the MDS issued on it, and otherwise only ends the revokes
 *    from before.  It is ignored once the cap is gone or was replaced by a new
 *    one.  Clients send such duplicates themselves (one when they drop the
 *    inode, one when the revoke arrives).
 *  - A release that is embedded in a request.  The request itself keeps its
 *    place, and the MDS does not handle the release again with it.
 *
 * What has to wait for its turn, and everything about the inode behind it:
 *  - A snap flush, and an update while the client has a cap snap to flush.
 *  - A request that is async and has the inode as the base of a path.  The
 *    client has done the operation already, relying on its caps on the
 *    directory.  For the same reason a flush of a directory waits if the
 *    client still has caps for such operations.
 *  - A release that is embedded in an async or replayed request, or that is not
 *    among the first releases of its request (MAX_HANDLED_RELEASES).
 *  - Any other kind of cap message.
 * And the MDS handles at most max_early of them before each message, and lists
 * at most max_entries per inode.
 *
 * What does not matter for the order:
 *  - Requests that only read (lookup, getattr, open without create or
 *    truncate, readdir, ...).  They report nothing about the client's caps,
 *    and the caps in the reply come from the MDS's own state when the request
 *    is handled.
 *  - Lease messages.  They are about a dentry, not about the caps of the
 *    directory that they name.
 *  - Requests that may write, are not async and only name the inode as the
 *    base of a path, as far as other cap updates are concerned.  They do not
 *    rely on the caps that the client held when it sent them.  A cap release
 *    does not overtake them: a file lock that the client gets with the request
 *    would be dropped with the cap.
 *    The ctime can go back when a flush overtakes such a request, because the
 *    request sets it to its own time when it is done.  That happens without
 *    these rules as well, if the request has to wait for a lock.
 *
 * The revoke stays on record until the client has given up all that was
 * revoked (revoke_done()), because an answer can be partial, and because the
 * MDS may have sent another revoke before it arrived.  After that, what the
 * client sends about the inode is not urgent any more, and must not hold up
 * other clients.
 *
 * Besides, a client's answer to a dentry lease revoke
 * (CEPH_MDS_LEASE_REVOKE_ACK from the kernel client,
 * CEPH_MDS_LEASE_RELEASE from the userspace client) is moved ahead of its
 * queued messages, unless one of them is a request that releases the lease of
 * the same dentry.  The answer makes the MDS forget a lease that the client
 * has already dropped, and only if the answer's seq is still the lease's.
 * While the revoke is unanswered the lease cannot change and no new one is
 * issued.  A release embedded in a request is different: the MDS drops
 * whatever lease the client has on the dentry, without looking at the seq.
 * If the answer went first, a lease that an earlier queued lookup is given in
 * between would be dropped by that release, although the client keeps it.
 *
 * The rules can be switched on and off at any time.  What was queued before
 * they were switched on is not in the lists, but counted.  As long as
 * something about an inode is among that, nothing about the inode is moved
 * ahead.  Nor is a revoke on record any more if the client had answered it in
 * part.  When they are switched off, the basic rules apply to what arrives.
 * A connection keeps its lists until nothing that is in them is queued.  Until
 * then, requests that only read do not matter for the order.  If the MDS sends
 * a revoke while the rules are off, what is in the lists about the inode waits
 * for its turn, or for the next message about the inode once they are on again.
 *
 * preprocess() runs in messenger threads without mds_lock.  dispatched() and
 * next_early() run in the dispatch thread, the latter under mds_lock, like
 * revoke_sent(), revoke_done(), retain_revokes() and trim_connections().  The
 * state is protected by its own lock.
 */
class CapAckExpediter {
public:
  explicit CapAckExpediter(CephContext *cct);
  ~CapAckExpediter();

  CapAckExpediter(const CapAckExpediter&) = delete;
  CapAckExpediter& operator=(const CapAckExpediter&) = delete;

  void set_enabled(bool e) {
    enabled = e;
  }
  bool is_enabled() const {
    return enabled;
  }
  // The extended rules.  They need the basic ones to be enabled.
  void set_extended(bool e) {
    extended = e;
  }
  bool is_extended() const {
    return extended;
  }

  // True if m may be handled ahead of earlier messages of its connection:
  // it was queued above the default priority, because preprocess() moved it
  // ahead or because the sender itself chose the priority, or next_early()
  // returned it.  Such a message must not be used to forget what an earlier
  // message may still need.
  static bool moved_ahead(const Message &m);

  // True if the MDS has to flush its journal when m has its turn, also if m was
  // handled early.
  static bool is_sync_update(const Message &m);

  // Messenger thread, before the message is queued for dispatch.
  void preprocess(const ceph::ref_t<Message> &m);
  // Dispatch thread, before the message is handled.  True if the message was
  // handled early and must be skipped (see is_sync_update(), though).
  //
  // With the extended rules (see may_be_extended()) this has to follow
  // next_early(), and mds_lock is not released in between and before m is
  // handled.  Otherwise something behind m could be handled before it.
  bool dispatched(const ceph::cref_t<Message> &m);

  // Something to handle before the next message.
  struct EarlyItem {
    enum Kind {
      UPDATE,          // a cap message
      RELEASE,         // an item of a cap release message
      REQUEST_RELEASE, // a release embedded in a request
    };
    Kind kind;
    client_t client;
    ceph::ref_t<Message> m;
    uint32_t index;    // of the release in the message
    epoch_t osd_epoch_barrier;  // the latest one that the client has sent
  };
  // Dispatch thread, before each message, until it returns false.  An item
  // that was returned has to be handled at once.
  bool next_early(EarlyItem &item);
  bool has_early() const {
    return num_early > 0;
  }
  // Whether the extended rules apply to any connection, or may soon, or
  // something is left of them.
  bool may_be_extended() const {
    return (enabled && extended) || num_described > 0 || num_early > 0;
  }
  // The most items to handle before one message.  mds_lock is held for all of
  // them, and what they have started may need it to finish.
  static constexpr int max_early = 32;

  // A revoke with sequence number seq was sent to client for ino.
  void revoke_sent(client_t client, inodeno_t ino, ceph_seq_t seq);
  // The client holds nothing any more that was revoked.
  void revoke_done(client_t client, inodeno_t ino);
  // Forget all revokes except those listed (the caps still being revoked).
  void retain_revokes(const std::vector<std::pair<client_t, inodeno_t>> &revoking);
  // Forget the counts of connections that are gone.
  void trim_connections();
  // After mark_down(): the messenger has dropped what was queued.
  void connection_closed(const Connection *con);

  // queued (connection, inode) pairs
  size_t get_num_queued() const;
  size_t get_num_connections() const;
  size_t get_num_revoking() const;
  uint64_t get_num_expedited() const;

private:
  struct Key {
    int64_t client;
    uint64_t ino;
    bool operator==(const Key &o) const {
      return client == o.client && ino == o.ino;
    }
  };
  struct KeyHash {
    size_t operator()(const Key &k) const {
      return std::hash<uint64_t>()(k.ino) ^
	(std::hash<int64_t>()(k.client) * 0x9e3779b97f4a7c15ULL);
    }
  };

  static void get_inos(const Message &m, std::vector<inodeno_t> &inos);
  static bool is_plain_update(const Message &m);
  static bool is_early_update(const MClientCaps &caps);
  static bool was_handled_early(const Message &m);
  static bool overtakes(const Message &m);
  static bool is_lease_answer(const Message &m);
  static epoch_t get_osd_epoch_barrier(const Message &m);
  static bool is_queue_message(const Message &m);
  static uint64_t dentry_key(inodeno_t dir, std::string_view dname);

  CephContext *cct;
  PerfCounters *logger = nullptr;
  std::atomic<bool> enabled{true};
  std::atomic<bool> extended{false};

  // How a queued message refers to an inode, see the extended rules.
  enum class Ref : uint8_t {
    UPDATE,          // a cap update that can be handled early
    RELEASE,         // an item of a cap release message
    REQUEST_RELEASE, // a release embedded in a request
    WRITE_PATH,      // a path of a request that may write and is not async
    OTHER,           // what has to wait for its turn
  };
  struct Entry {
    ceph::ref_t<Message> m;
    uint32_t index;  // of the release in the message
    Ref ref;
    bool done = false;  // handled early
  };
  struct InoList {
    // in the order of arrival; nearly always there is just one
    boost::container::small_vector<Entry, 1> entries;
    // further ones, behind those, that are only counted
    uint32_t more = 0;
    // next_early() will look at it
    bool noted = false;
  };
  // of one inode
  static constexpr size_t max_entries = 256;

  // What is queued on a connection, for the extended rules.
  struct Queue {
    std::unordered_map<uint64_t, InoList> inos;
    // requests that release a dentry lease, per dentry_key()
    std::unordered_map<uint64_t, uint32_t> lease_releases;
    // The queued messages in the order of arrival, first those that overtake
    // others.  Only the addresses are used: the messenger may have dropped a
    // message.
    std::deque<const Message*> msgs[2];
    // the sequence number of the first one
    uint64_t first_seq = 0;
    // messages that an entry refers to
    size_t held = 0;

    bool empty() const {
      return msgs[0].empty() && msgs[1].empty();
    }
  };

  struct ConnQueued {
    // Holds the connection, so that its address is not reused while it
    // is a key.
    ConnectionRef con;
    int64_t client = 0;
    // queued, not yet dispatched messages per inode, for the basic rules
    std::unordered_map<uint64_t, uint32_t> inos;
    // what was queued since the extended rules apply
    std::unique_ptr<Queue> queue;
    // the latest one in a queued message
    epoch_t osd_epoch_barrier = 0;
    // The sequence number of the last message, 0 if only the basic rules
    // applied to it.
    uint64_t last_seq = 0;
  };
  using queued_map = std::unordered_map<const Connection*, ConnQueued>;

  // Where next_early() has to look for something that can be handled.  It
  // finds what that is, if anything, when it looks.
  struct Noted {
    const Connection *con;
    uint64_t ino;
  };

  // Calls f(ino, ref, index) for every reference that matters.
  template<typename F>
  static void for_each_ref(const Message &m, F &&f);

  bool preprocess_extended(const ceph::ref_t<Message> &m);

  // These need the lock.
  void add_queue(ConnQueued &c);
  void check_peer_reset(ConnQueued &c, uint64_t seq, ConnQueued &old);
  static bool remove_listed(Queue &d, const ceph::cref_t<Message> &m,
			    std::vector<uint64_t> &next);
  bool is_urgent(const ConnQueued &c, uint64_t ino) const;
  static Entry *next_entry(InoList &list, bool *all = nullptr);
  bool note_early(ConnQueued &c, uint64_t ino);
  void handle_entry(ConnQueued &c, Entry &e, EarlyItem &item);
  void queue_is_gone(const ConnQueued &c);
  queued_map::iterator forget(queued_map::iterator q, ConnQueued &old);

  mutable ceph::mutex lock = ceph::make_mutex("CapAckExpediter::lock");
  // Queued messages per connection.  When the messenger drops queued
  // messages without dispatching them (the connection is closed, or the
  // peer reset its session and the connection object lives on), their
  // counts stay behind; that only keeps later answers for those inodes in
  // queue order.  trim_connections() removes them once the connection is
  // gone.  What is in lists is forgotten when the MDS closes the connection,
  // or when lower sequence numbers show that the peer has reset its session.
  queued_map queued;
  // Seq of the oldest unanswered revoke per client and inode.
  std::unordered_map<Key, ceph_seq_t, KeyHash> revoking;

  // For the extended rules:
  // the connections with a Queue, per client
  std::unordered_map<int64_t, const Connection*> client_con;
  std::atomic<size_t> num_described{0};
  // where next_early() looks, in this order
  std::deque<Noted> early;
  std::atomic<size_t> num_early{0};
};

#endif
