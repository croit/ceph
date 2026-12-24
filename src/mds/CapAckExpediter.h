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
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/ceph_mutex.h"
#include "include/fs_types.h"
#include "include/msgr.h"
#include "include/types.h"
#include "msg/Connection.h"
#include "msg/Message.h"

class CephContext;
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
 * preprocess() runs in messenger threads without mds_lock, dispatched() in
 * the dispatch thread, revoke_sent(), retain_revokes() and
 * trim_connections() under mds_lock.  The state is protected by its own
 * lock.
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

  // True if m was queued above the default priority, so that it may be
  // handled ahead of earlier messages of its connection: preprocess() moved
  // it ahead, or the sender itself chose the priority.  Such a message must
  // not be used to forget what an earlier message may still need.
  static bool moved_ahead(const Message &m) {
    return m.get_priority() > CEPH_MSG_PRIO_DEFAULT;
  }

  // Messenger thread, before the message is queued for dispatch.
  void preprocess(const ceph::ref_t<Message> &m);
  // Dispatch thread, before the message is handled.
  void dispatched(const ceph::cref_t<Message> &m);

  // A revoke with sequence number seq was sent to client for ino.
  void revoke_sent(client_t client, inodeno_t ino, ceph_seq_t seq);
  // Forget all revokes except those listed (the caps still being revoked).
  void retain_revokes(const std::vector<std::pair<client_t, inodeno_t>> &revoking);
  // Forget the counts of connections that are gone.
  void trim_connections();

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

  CephContext *cct;
  PerfCounters *logger = nullptr;
  std::atomic<bool> enabled{true};

  struct ConnQueued {
    // Holds the connection, so that its address is not reused while it
    // is a key.
    ConnectionRef con;
    // queued, not yet dispatched messages per inode
    std::unordered_map<uint64_t, uint32_t> inos;
  };

  mutable ceph::mutex lock = ceph::make_mutex("CapAckExpediter::lock");
  // Queued messages per connection.  When the messenger drops queued
  // messages without dispatching them (the connection is closed, or the
  // peer reset its session and the connection object lives on), their
  // counts stay behind; that only keeps later answers for those inodes in
  // queue order.  trim_connections() removes them once the connection is
  // gone.
  std::unordered_map<const Connection*, ConnQueued> queued;
  // Seq of the oldest unanswered revoke per client and inode.
  std::unordered_map<Key, ceph_seq_t, KeyHash> revoking;
};

#endif
