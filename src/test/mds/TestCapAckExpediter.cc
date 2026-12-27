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

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "gtest/gtest.h"

#include "common/ceph_context.h"
#include "common/perf_counters.h"
#include "common/perf_counters_collection.h"
#include "global/global_context.h"
#include "include/ceph_fs.h"
#include "include/filepath.h"
#include "mds/CapAckExpediter.h"
#include "messages/MClientCapRelease.h"
#include "messages/MClientCaps.h"
#include "messages/MClientLease.h"
#include "messages/MClientRequest.h"
#include "messages/MClientSession.h"
#include "msg/Connection.h"

namespace {

constexpr int64_t CLIENT = 4242;
constexpr int64_t OTHER_CLIENT = 4343;

class FakeConnection : public Connection {
public:
  FakeConnection() : Connection(g_ceph_context, nullptr) {}
  bool is_connected() override { return true; }
  int send_message(Message *m) override { m->put(); return 0; }
  void send_keepalive() override {}
  void mark_down() override {}
  void mark_disposable() override {}
  entity_addr_t get_peer_socket_addr() const override { return {}; }
};

ConnectionRef new_connection()
{
  return ceph::make_ref<FakeConnection>();
}

// one open connection per client
const ConnectionRef &connection_of(int64_t client)
{
  // Never destroyed: the connections refer to g_ceph_context, which main()
  // releases before static objects are destroyed.
  static auto *cons = new std::map<int64_t, ConnectionRef>;
  auto &con = (*cons)[client];
  if (!con)
    con = new_connection();
  return con;
}

void set_sender(Message &m, int64_t client, ConnectionRef con = nullptr)
{
  m.set_src(entity_name_t::CLIENT(client));
  m.set_connection(con ? std::move(con) : connection_of(client));
}

ceph::ref_t<MClientCaps> caps_msg(inodeno_t ino, ceph_seq_t seq,
				  int op = CEPH_CAP_OP_UPDATE, int dirty = 0,
				  int64_t client = CLIENT,
				  ConnectionRef con = nullptr)
{
  auto m = ceph::make_message<MClientCaps>(op, ino, inodeno_t(1), 1, seq,
					   CEPH_CAP_PIN, 0, dirty, 0, 0);
  set_sender(*m, client, std::move(con));
  m->set_priority(CEPH_MSG_PRIO_DEFAULT);
  return m;
}

bool expedited(const ceph::ref_t<Message> &m)
{
  return m->get_priority() == CEPH_MSG_PRIO_HIGH;
}

// preprocess() as the messenger does it, then report whether the
// message was moved ahead.
bool queue(CapAckExpediter &e, const ceph::ref_t<Message> &m)
{
  e.preprocess(m);
  return expedited(m);
}

} // namespace

TEST(CapAckExpediter, AnswerOvertakesBurstForOtherInodes)
{
  CapAckExpediter e(g_ceph_context);
  std::vector<ceph::ref_t<Message>> burst;
  for (uint64_t i = 0; i < 1000; i++) {
    auto m = caps_msg(inodeno_t(0x10000 + i), 1);
    EXPECT_FALSE(queue(e, m));
    burst.push_back(m);
  }
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto ack = caps_msg(inodeno_t(0x100), 5);
  EXPECT_TRUE(queue(e, ack));
  EXPECT_EQ(1u, e.get_num_expedited());
  // the revoke is answered; nothing more to move ahead
  EXPECT_EQ(0u, e.get_num_revoking());
  auto again = caps_msg(inodeno_t(0x100), 5);
  EXPECT_FALSE(queue(e, again));

  for (auto &m : burst)
    e.dispatched(m);
  e.dispatched(ack);
  e.dispatched(again);
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_EQ(0u, e.get_num_connections());
}

TEST(CapAckExpediter, MessageSentBeforeTheRevokeIsNotAnAnswer)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto old = caps_msg(inodeno_t(0x100), 4);
  EXPECT_FALSE(queue(e, old));
  EXPECT_EQ(1u, e.get_num_revoking());
  // the answer still must not overtake the older message for the same inode
  auto ack = caps_msg(inodeno_t(0x100), 5);
  EXPECT_FALSE(queue(e, ack));
  EXPECT_EQ(0u, e.get_num_expedited());
}

TEST(CapAckExpediter, EarlierMessageForSameInodeKeepsOrder)
{
  CapAckExpediter e(g_ceph_context);
  auto first = caps_msg(inodeno_t(0x100), 3);
  EXPECT_FALSE(queue(e, first));
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto ack = caps_msg(inodeno_t(0x100), 5);
  EXPECT_FALSE(queue(e, ack));

  // once the earlier messages are dispatched, a new answer may move ahead
  e.dispatched(first);
  e.dispatched(ack);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 7);
  auto ack2 = caps_msg(inodeno_t(0x100), 7);
  EXPECT_TRUE(queue(e, ack2));
}

TEST(CapAckExpediter, OnlyPlainUpdatesMoveAhead)
{
  CapAckExpediter e(g_ceph_context);
  uint64_t ino = 0x100;
  auto check = [&](ceph::ref_t<MClientCaps> m) {
    e.revoke_sent(CLIENT, inodeno_t(m->get_ino()), m->get_seq());
    bool r = queue(e, m);
    e.dispatched(m);
    return r;
  };

  EXPECT_FALSE(check(caps_msg(inodeno_t(ino++), 5, CEPH_CAP_OP_UPDATE,
			      CEPH_CAP_FILE_WR)));
  EXPECT_FALSE(check(caps_msg(inodeno_t(ino++), 5, CEPH_CAP_OP_FLUSHSNAP)));
  EXPECT_FALSE(check(caps_msg(inodeno_t(ino++), 5, CEPH_CAP_OP_RELEASE)));
  {
    auto m = caps_msg(inodeno_t(ino++), 5);
    m->set_client_tid(17);
    EXPECT_FALSE(check(m));
  }
  {
    auto m = caps_msg(inodeno_t(ino++), 5);
    m->flags = MClientCaps::FLAG_SYNC;
    EXPECT_FALSE(check(m));
  }
  {
    auto m = caps_msg(inodeno_t(ino++), 5);
    m->flags = MClientCaps::FLAG_PENDING_CAPSNAP;
    EXPECT_FALSE(check(m));
  }
  {
    auto m = caps_msg(inodeno_t(ino++), 5);
    m->flags = MClientCaps::FLAG_NO_CAPSNAP;
    EXPECT_TRUE(check(m));
  }
  EXPECT_TRUE(check(caps_msg(inodeno_t(ino++), 5)));
  EXPECT_EQ(2u, e.get_num_expedited());
  EXPECT_EQ(0u, e.get_num_revoking());
  EXPECT_EQ(0u, e.get_num_queued());
}

TEST(CapAckExpediter, EarlierReleasesRequestsAndLeasesKeepOrder)
{
  CapAckExpediter e(g_ceph_context);
  std::vector<ceph::ref_t<Message>> earlier;

  auto rel = ceph::make_message<MClientCapRelease>();
  ceph_mds_cap_item item{};
  item.ino = 0x100;
  rel->caps.push_back(item);
  earlier.push_back(rel);

  auto req = ceph::make_message<MClientRequest>(CEPH_MDS_OP_CREATE);
  req->set_filepath(filepath("x", inodeno_t(0x200)));
  req->set_filepath2(filepath("y", inodeno_t(0x300)));
  ceph_mds_request_release rr{};
  rr.ino = 0x400;
  req->releases.push_back(MClientRequest::Release(rr, ""));
  earlier.push_back(req);

  auto lease = ceph::make_message<MClientLease>(CEPH_MDS_LEASE_RELEASE, 1,
						CEPH_LEASE_VALID, 0x500, 1,
						CEPH_NOSNAP, "x");
  earlier.push_back(lease);

  for (auto &m : earlier) {
    set_sender(*m, CLIENT);
    e.preprocess(m);
  }

  const std::vector<uint64_t> inos = {0x100, 0x200, 0x300, 0x400, 0x500};
  std::vector<ceph::ref_t<Message>> acks;
  for (auto ino : inos) {
    e.revoke_sent(CLIENT, inodeno_t(ino), 5);
    auto ack = caps_msg(inodeno_t(ino), 5);
    EXPECT_FALSE(queue(e, ack)) << std::hex << ino;
    acks.push_back(ack);
  }

  for (auto &m : earlier)
    e.dispatched(m);
  for (auto &m : acks)
    e.dispatched(m);
  EXPECT_EQ(0u, e.get_num_queued());
  for (auto ino : inos) {
    e.revoke_sent(CLIENT, inodeno_t(ino), 6);
    EXPECT_TRUE(queue(e, caps_msg(inodeno_t(ino), 6))) << std::hex << ino;
  }
}

TEST(CapAckExpediter, DisabledStillCounts)
{
  CapAckExpediter e(g_ceph_context);
  e.set_enabled(false);
  auto first = caps_msg(inodeno_t(0x100), 1);
  EXPECT_FALSE(queue(e, first));
  e.revoke_sent(CLIENT, inodeno_t(0x200), 5);
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x200), 5)));

  // a message queued while disabled still keeps the order after enabling
  e.set_enabled(true);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x100), 5)));
  EXPECT_EQ(0u, e.get_num_expedited());
}

TEST(CapAckExpediter, OtherSendersAreSeparate)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  // another client's message about the same inode neither moves nor blocks
  auto other = caps_msg(inodeno_t(0x100), 5, CEPH_CAP_OP_UPDATE, 0,
			OTHER_CLIENT);
  EXPECT_FALSE(queue(e, other));
  // messages from daemons are ignored
  auto mds = caps_msg(inodeno_t(0x100), 5);
  mds->set_src(entity_name_t::MDS(0));
  EXPECT_FALSE(queue(e, mds));
  EXPECT_EQ(1u, e.get_num_queued());

  EXPECT_TRUE(queue(e, caps_msg(inodeno_t(0x100), 5)));
}

TEST(CapAckExpediter, OrderIsKeptPerConnection)
{
  // The messenger only keeps the order of one connection's messages, so a
  // message still queued on the client's old connection does not hold back
  // an answer on its new one.
  CapAckExpediter e(g_ceph_context);
  auto old_con = new_connection();
  auto new_con = new_connection();
  auto old_msg = caps_msg(inodeno_t(0x100), 3, CEPH_CAP_OP_UPDATE, 0, CLIENT,
			  old_con);
  EXPECT_FALSE(queue(e, old_msg));
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto ack = caps_msg(inodeno_t(0x100), 5, CEPH_CAP_OP_UPDATE, 0, CLIENT,
		      new_con);
  EXPECT_TRUE(queue(e, ack));
  EXPECT_EQ(2u, e.get_num_connections());
}

TEST(CapAckExpediter, CountsOfDroppedMessagesKeepOrderUntilConnectionIsGone)
{
  CapAckExpediter e(g_ceph_context);
  auto con = new_connection();
  auto m = caps_msg(inodeno_t(0x100), 3, CEPH_CAP_OP_UPDATE, 0, CLIENT, con);
  EXPECT_FALSE(queue(e, m));

  // a queued message keeps its connection even if nothing else does
  auto pending_con = new_connection();
  auto pending = caps_msg(inodeno_t(0x200), 3, CEPH_CAP_OP_UPDATE, 0, CLIENT,
			  pending_con);
  EXPECT_FALSE(queue(e, pending));
  pending_con.reset();
  e.trim_connections();
  EXPECT_EQ(2u, e.get_num_connections());

  // The messenger drops m without dispatching it (connection reset).  While
  // the connection is open, its count stays and keeps the answer in order.
  m.reset();
  e.trim_connections();
  EXPECT_EQ(2u, e.get_num_connections());
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto ack = caps_msg(inodeno_t(0x100), 5, CEPH_CAP_OP_UPDATE, 0, CLIENT, con);
  EXPECT_FALSE(queue(e, ack));
  e.dispatched(ack);
  EXPECT_EQ(2u, e.get_num_queued());

  // once the connection is closed and released, its counts are forgotten
  ack.reset();
  con.reset();
  e.trim_connections();
  EXPECT_EQ(1u, e.get_num_connections());
  EXPECT_EQ(1u, e.get_num_queued());

  e.dispatched(pending);
  EXPECT_EQ(0u, e.get_num_connections());
  EXPECT_EQ(0u, e.get_num_queued());
}

TEST(CapAckExpediter, MessagesWithoutConnectionAreIgnored)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto m = caps_msg(inodeno_t(0x100), 5);
  m->set_connection(nullptr);
  EXPECT_FALSE(queue(e, m));
  e.dispatched(m);
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_EQ(1u, e.get_num_revoking());
}

TEST(CapAckExpediter, RetainRevokesAndOldestSeq)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 9);  // the oldest seq is kept
  e.revoke_sent(CLIENT, inodeno_t(0x200), 5);
  e.revoke_sent(OTHER_CLIENT, inodeno_t(0x100), 5);
  EXPECT_EQ(3u, e.get_num_revoking());

  e.retain_revokes({{client_t(CLIENT), inodeno_t(0x100)}});
  EXPECT_EQ(1u, e.get_num_revoking());
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x200), 5)));
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x100), 5, CEPH_CAP_OP_UPDATE, 0,
				 OTHER_CLIENT)));
  EXPECT_TRUE(queue(e, caps_msg(inodeno_t(0x100), 5)));
}

TEST(CapAckExpediter, SeqWrapAround)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 0xfffffffeu);
  EXPECT_TRUE(queue(e, caps_msg(inodeno_t(0x100), 1)));
}

TEST(CapAckExpediter, SecondRevokeBeforeTheAnswerKeepsTheOldestSeq)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 7);
  // the answer to the first revoke is moved ahead ...
  EXPECT_TRUE(queue(e, caps_msg(inodeno_t(0x100), 5)));
  // ... and only that one; the answer to the second stays in order
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x100), 7)));
  EXPECT_EQ(0u, e.get_num_revoking());
}

TEST(CapAckExpediter, FlushAnswerConsumesTheRevoke)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto flush = caps_msg(inodeno_t(0x100), 5, CEPH_CAP_OP_UPDATE,
			CEPH_CAP_FILE_WR);
  EXPECT_FALSE(queue(e, flush));
  EXPECT_EQ(0u, e.get_num_revoking());
  e.dispatched(flush);
  // a plain update after it is not an answer any more
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x100), 5)));
}

TEST(CapAckExpediter, RequestWithoutSecondPathCountsOnlyItsInode)
{
  CapAckExpediter e(g_ceph_context);
  auto req = ceph::make_message<MClientRequest>(CEPH_MDS_OP_GETATTR);
  req->set_filepath(filepath("", inodeno_t(0x200)));
  set_sender(*req, CLIENT);
  e.preprocess(req);
  // not inode 0 of the empty second path
  EXPECT_EQ(1u, e.get_num_queued());
  e.dispatched(req);
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_EQ(0u, e.get_num_connections());
}

TEST(CapAckExpediter, RevokeWhileDisabledIsAnsweredOnceEnabled)
{
  CapAckExpediter e(g_ceph_context);
  e.set_enabled(false);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  e.set_enabled(true);
  EXPECT_TRUE(queue(e, caps_msg(inodeno_t(0x100), 5)));
}

TEST(CapAckExpediter, RetainNothingForgetsAllRevokes)
{
  CapAckExpediter e(g_ceph_context);
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  e.revoke_sent(OTHER_CLIENT, inodeno_t(0x200), 5);
  e.retain_revokes({});
  EXPECT_EQ(0u, e.get_num_revoking());
  EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x100), 5)));
}

TEST(CapAckExpediter, PriorityIsOnlyChangedWhenMovingAhead)
{
  CapAckExpediter e(g_ceph_context);
  auto plain = caps_msg(inodeno_t(0x100), 1);
  EXPECT_FALSE(queue(e, plain));
  EXPECT_EQ(CEPH_MSG_PRIO_DEFAULT, plain->get_priority());
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  // an answer kept in order: an earlier message about the inode is queued
  auto kept = caps_msg(inodeno_t(0x100), 5);
  EXPECT_FALSE(queue(e, kept));
  EXPECT_EQ(CEPH_MSG_PRIO_DEFAULT, kept->get_priority());
}

ceph::ref_t<MClientSession> session_msg(int op, int64_t client = CLIENT)
{
  auto m = ceph::make_message<MClientSession>(op, 1);
  set_sender(*m, client);
  m->set_priority(CEPH_MSG_PRIO_DEFAULT);
  return m;
}

TEST(CapAckExpediter, RenewalMovesAheadOfQueuedMessages)
{
  CapAckExpediter e(g_ceph_context);
  // nothing queued: the renewal keeps its priority
  EXPECT_FALSE(queue(e, session_msg(CEPH_SESSION_REQUEST_RENEWCAPS)));

  for (int i = 0; i < 100; i++)
    EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x1000 + i), 1)));
  EXPECT_TRUE(queue(e, session_msg(CEPH_SESSION_REQUEST_RENEWCAPS)));
  // other session messages are left in order
  EXPECT_FALSE(queue(e, session_msg(CEPH_SESSION_REQUEST_CLOSE)));
  // another client's renewal is not behind this burst
  EXPECT_FALSE(queue(e, session_msg(CEPH_SESSION_REQUEST_RENEWCAPS,
				    OTHER_CLIENT)));
}

TEST(CapAckExpediter, RenewalIsNotMovedWhileDisabled)
{
  CapAckExpediter e(g_ceph_context);
  e.set_enabled(false);
  for (int i = 0; i < 10; i++)
    EXPECT_FALSE(queue(e, caps_msg(inodeno_t(0x1000 + i), 1)));
  auto renew = session_msg(CEPH_SESSION_REQUEST_RENEWCAPS);
  EXPECT_FALSE(queue(e, renew));
  EXPECT_EQ(CEPH_MSG_PRIO_DEFAULT, renew->get_priority());
  e.set_enabled(true);
  EXPECT_TRUE(queue(e, session_msg(CEPH_SESSION_REQUEST_RENEWCAPS)));
}

TEST(CapAckExpediter, RenewalAfterTheBurstWasHandledKeepsPriority)
{
  CapAckExpediter e(g_ceph_context);
  std::vector<ceph::ref_t<Message>> burst;
  for (int i = 0; i < 10; i++) {
    burst.push_back(caps_msg(inodeno_t(0x1000 + i), 1));
    EXPECT_FALSE(queue(e, burst.back()));
  }
  for (const auto &m : burst)
    e.dispatched(m);
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_FALSE(queue(e, session_msg(CEPH_SESSION_REQUEST_RENEWCAPS)));
}

// The handlers must not trim the session's completed flushes and requests
// on a message that was moved ahead; moved_ahead() is how they tell.
TEST(CapAckExpediter, MovedAheadMessagesCanBeTold)
{
  CapAckExpediter e(g_ceph_context);
  std::vector<ceph::ref_t<Message>> queued;

  // an ordinary message
  auto first = caps_msg(inodeno_t(0x200), 1);
  EXPECT_FALSE(queue(e, first));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*first));
  queued.push_back(first);

  // an answer that is moved ahead
  e.revoke_sent(CLIENT, inodeno_t(0x100), 5);
  auto ack = caps_msg(inodeno_t(0x100), 5);
  EXPECT_TRUE(queue(e, ack));
  EXPECT_TRUE(CapAckExpediter::moved_ahead(*ack));
  queued.push_back(ack);

  // an answer that stays in order
  e.revoke_sent(CLIENT, inodeno_t(0x200), 5);
  auto kept = caps_msg(inodeno_t(0x200), 5);
  EXPECT_FALSE(queue(e, kept));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*kept));
  queued.push_back(kept);

  // a renewal behind the queued messages is moved ahead
  auto renew = session_msg(CEPH_SESSION_REQUEST_RENEWCAPS);
  EXPECT_TRUE(queue(e, renew));
  EXPECT_TRUE(CapAckExpediter::moved_ahead(*renew));

  // with nothing queued, a renewal stays in order
  for (const auto &m : queued)
    e.dispatched(m);
  auto later = session_msg(CEPH_SESSION_REQUEST_RENEWCAPS);
  EXPECT_FALSE(queue(e, later));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*later));

  // nor is anything marked while the option is off
  e.set_enabled(false);
  e.revoke_sent(CLIENT, inodeno_t(0x300), 5);
  auto off = caps_msg(inodeno_t(0x300), 5);
  EXPECT_FALSE(queue(e, off));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*off));
}

/*
 * The extended rules
 */

namespace {

/*
 * A messenger and an MDS, reduced to the order in which messages are handled.
 */
class CapAckExtended : public ::testing::Test {
protected:
  static constexpr uint64_t A = 0x100, B = 0x200, C = 0x300;

  CapAckExpediter e{g_ceph_context};

  void SetUp() override {
    e.set_extended(true);
  }

  // The messenger receives a message.
  void receive(const std::string &name, const ceph::ref_t<Message> &m) {
    auto &q = queues[m->get_connection().get()];
    m->set_seq(++q.seq);
    names[m.get()] = name;
    e.preprocess(m);
    (expedited(m) ? high : normal).push_back(m);
  }
  // messages about other inodes: b0, b1, ...
  void burst(int n, int64_t client = CLIENT) {
    for (int i = 0; i < n; i++)
      receive("b" + std::to_string(i), update(0x10000 + i, 1, client));
  }
  void revoke(uint64_t ino, ceph_seq_t seq = 5, int64_t client = CLIENT) {
    e.revoke_sent(client, inodeno_t(ino), seq);
  }

  // MDSDaemon::ms_dispatch2() for the next message.  Returns what is
  // handled: "name^" was queued ahead of others, "name!" is handled before
  // its turn, and "name.n!" is a single release of a message.
  std::string dispatch() {
    std::string s;
    CapAckExpediter::EarlyItem item;
    while (e.next_early(item)) {
      s += names[item.m.get()];
      if (item.kind != CapAckExpediter::EarlyItem::UPDATE)
	s += "." + std::to_string(item.index);
      s += "! ";
    }
    auto &q = high.empty() ? normal : high;
    if (!q.empty()) {
      auto m = q.front();
      q.pop_front();
      if (!e.dispatched(m))
	s += names[m.get()] + (expedited(m) ? "^ " : " ");
    }
    if (!s.empty())
      s.pop_back();
    return s;
  }
  // until the queue is empty
  std::string dispatch_all() {
    std::string s;
    while (!high.empty() || !normal.empty()) {
      auto n = dispatch();
      if (!s.empty() && !n.empty())
	s += " ";
      s += n;
    }
    EXPECT_EQ(0u, e.get_num_queued());
    EXPECT_EQ(0u, e.get_num_connections());
    return s;
  }

  static ceph::ref_t<MClientCaps> update(uint64_t ino, ceph_seq_t seq = 5,
					 int64_t client = CLIENT) {
    return caps_msg(inodeno_t(ino), seq, CEPH_CAP_OP_UPDATE, 0, client);
  }
  static ceph::ref_t<MClientCaps> flush(uint64_t ino, ceph_seq_t seq = 5,
					int op = CEPH_CAP_OP_UPDATE) {
    auto m = caps_msg(inodeno_t(ino), seq, op, CEPH_CAP_FILE_WR);
    m->set_client_tid(17);
    return m;
  }
  static ceph::ref_t<MClientCapRelease> release(
    const std::vector<uint64_t> &inos, int64_t client = CLIENT) {
    auto m = ceph::make_message<MClientCapRelease>();
    for (auto ino : inos) {
      ceph_mds_cap_item item{};
      item.ino = ino;
      m->caps.push_back(item);
    }
    set_sender(*m, client);
    m->set_priority(CEPH_MSG_PRIO_DEFAULT);
    return m;
  }
  static ceph::ref_t<MClientRequest> request(int op, uint64_t ino,
					     uint64_t ino2 = 0) {
    auto m = ceph::make_message<MClientRequest>(op);
    m->set_filepath(filepath("name", inodeno_t(ino)));
    if (ino2)
      m->set_filepath2(filepath("name2", inodeno_t(ino2)));
    set_sender(*m, CLIENT);
    m->set_priority(CEPH_MSG_PRIO_DEFAULT);
    return m;
  }
  static void add_release(MClientRequest &m, uint64_t ino,
			  const std::string &dname = "") {
    ceph_mds_request_release r{};
    r.ino = ino;
    m.releases.push_back(MClientRequest::Release(r, dname));
  }
  static ceph::ref_t<MClientLease> lease(int action, uint64_t dir,
					 const std::string &dname) {
    auto m = ceph::make_message<MClientLease>(
      action, ceph_seq_t(1), CEPH_LOCK_DN, dir, CEPH_NOSNAP, CEPH_NOSNAP,
      dname);
    set_sender(*m, CLIENT);
    m->set_priority(CEPH_MSG_PRIO_DEFAULT);
    return m;
  }

  static uint64_t perf_counter(const std::string &name) {
    uint64_t value = 0;
    g_ceph_context->get_perfcounters_collection()->with_counters(
      [&](const PerfCountersCollectionImpl::CounterMap &counters) {
	value = counters.at("mds_cap_ack." + name).data->u64;
    });
    return value;
  }

  struct Counter {
    uint64_t seq = 0;
  };
  std::map<const Connection*, Counter> queues;
  std::map<const Message*, std::string> names;
  std::deque<ceph::ref_t<Message>> high, normal;
};

} // namespace

TEST_F(CapAckExtended, FlushOvertakesOtherInodes)
{
  // it leaves the queue at once
  burst(3);
  revoke(A);
  receive("flush", flush(A));
  EXPECT_TRUE(CapAckExpediter::moved_ahead(*high.back()));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*normal.back()));
  EXPECT_EQ("flush^ b0 b1 b2", dispatch_all());

  // it was queued before the revoke
  burst(3);
  receive("flush", flush(B));
  revoke(B);
  EXPECT_FALSE(expedited(normal.back()));
  EXPECT_EQ("flush! b0", dispatch());
  EXPECT_TRUE(CapAckExpediter::moved_ahead(*normal.back()));
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*normal.front()));
  // it is skipped when its turn comes
  EXPECT_EQ("b1 b2", dispatch_all());
}

TEST_F(CapAckExtended, OptionsAreIndependent)
{
  // the extended rules need the basic ones
  e.set_enabled(false);
  burst(2);
  revoke(A);
  receive("flush", flush(A));
  receive("update", update(A));
  receive("release", release({A}));
  revoke(A);
  EXPECT_EQ("b0 b1 flush update release", dispatch_all());

  // and the basic ones do without
  e.set_enabled(true);
  e.set_extended(false);
  EXPECT_FALSE(e.may_be_extended());
  burst(2);
  revoke(A);
  revoke(B);
  receive("flush", flush(A));
  receive("update", update(B));
  EXPECT_EQ("update^ b0 b1 flush", dispatch_all());
}

TEST_F(CapAckExtended, WhatIsQueuedAboutTheInodeGoesFirst)
{
  // sent before the revoke arrived, the answer, and a later update
  burst(2);
  receive("old", update(A, 3));
  receive("flush", flush(A, 4));
  receive("b2", update(0x20000));
  revoke(A);
  receive("answer", update(A));
  receive("late", flush(A));
  EXPECT_EQ("old! flush! answer! late! b0", dispatch());
  EXPECT_EQ("b1 b2", dispatch_all());
}

TEST_F(CapAckExtended, QueuedAnswerIsHandledWhenTheRevokeIsSent)
{
  burst(2);
  receive("update", update(A, 4));
  EXPECT_EQ("b0", dispatch());
  revoke(A);
  EXPECT_EQ("update! b1", dispatch_all());
}

TEST_F(CapAckExtended, PartialAnswerDoesNotEndTheRevoke)
{
  burst(3);
  revoke(A);
  receive("partial", update(A));
  EXPECT_EQ("partial^", dispatch());
  EXPECT_EQ(1u, e.get_num_revoking());
  receive("rest", flush(A));
  EXPECT_EQ("rest^", dispatch());

  // the Locker finds that it is over
  e.retain_revokes({});
  receive("later", flush(A));
  EXPECT_EQ("b0 b1 b2 later", dispatch_all());
}

TEST_F(CapAckExtended, OnlyAPlainAnswerOvertakesOtherClients)
{
  // With nothing else queued it is next on its connection anyway.
  burst(1, OTHER_CLIENT);
  revoke(A);
  revoke(B);
  revoke(C);
  receive("old", update(C, 4));
  EXPECT_FALSE(expedited(normal.back()));
  EXPECT_EQ("b0", dispatch());
  EXPECT_EQ("old", dispatch_all());

  burst(1, OTHER_CLIENT);
  receive("flush", flush(A));
  EXPECT_FALSE(expedited(normal.back()));
  EXPECT_EQ("b0 flush", dispatch_all());

  burst(1, OTHER_CLIENT);
  receive("answer", update(B));
  EXPECT_TRUE(expedited(high.back()));
  // what follows it does not overtake it
  receive("flush", flush(B));
  EXPECT_EQ("answer! flush! b0", dispatch_all());

  // What was handled early stays queued until its turn comes.  So all that
  // arrives now has something to overtake.
  burst(3, OTHER_CLIENT);
  receive("flush", flush(A));
  EXPECT_EQ("b0", dispatch());
  receive("flush 2", flush(A));
  EXPECT_EQ("flush! flush 2! b1", dispatch());
  EXPECT_EQ(2u, normal.size() - 1);
  receive("flush 3", flush(C));
  EXPECT_TRUE(expedited(high.back()));
  receive("release", release({B}));
  EXPECT_EQ("release.0! flush 3^", dispatch());
  EXPECT_EQ("b2 release", dispatch_all());

  // nor do releases have anything to overtake
  burst(1, OTHER_CLIENT);
  receive("release", release({A}));
  EXPECT_FALSE(e.has_early());
  EXPECT_EQ("b0 release", dispatch_all());
  burst(1, OTHER_CLIENT);
  auto unlink = request(CEPH_MDS_OP_UNLINK, B);
  add_release(*unlink, A);
  receive("unlink", unlink);
  EXPECT_FALSE(e.has_early());
  EXPECT_EQ("b0 unlink", dispatch_all());
}

TEST_F(CapAckExtended, NotedForAnEarlierRevoke)
{
  burst(3);
  receive("old", flush(A));
  revoke(A);
  // The revoke is over before the MDS gets to handle that early.
  e.retain_revokes({});
  receive("new", flush(A));
  EXPECT_EQ("b0", dispatch());
  EXPECT_FALSE(e.has_early());
  revoke(A, 7);
  receive("answer", update(A, 7));
  EXPECT_EQ("old! new! answer! b1", dispatch());
  EXPECT_EQ("b2", dispatch_all());
}

TEST_F(CapAckExtended, PutBackAndNotedAgain)
{
  // Between two early items a revoke can end, and the next one can start.  Then
  // the order in which things were noted is not the one they have to go in.
  burst(1);
  receive("a", update(A));
  receive("a 2", update(A));
  receive("b", update(B));
  revoke(A);
  revoke(B);
  receive("a 3", update(A));
  std::string s;
  CapAckExpediter::EarlyItem item;
  for (int i = 0; e.next_early(item); i++) {
    s += names[item.m.get()] + " ";
    if (i == 0)
      e.revoke_done(CLIENT, inodeno_t(A));
    if (i == 1)
      revoke(A, 9);
  }
  EXPECT_EQ("a b a 2 a 3 ", s);
  EXPECT_EQ("b0", dispatch_all());
}

TEST_F(CapAckExtended, CapReleaseOvertakesOtherInodes)
{
  // One release answers the revoke.  It is handled again with its message.
  burst(2);
  receive("release", release({B, A, C}));
  revoke(A);
  EXPECT_EQ("release.1! b0", dispatch());
  EXPECT_FALSE(CapAckExpediter::moved_ahead(*normal.back()));
  EXPECT_EQ("b1 release", dispatch_all());

  burst(2);
  revoke(C);
  receive("release", release({B, A, C}));
  EXPECT_EQ("release.1! release.2! b0", dispatch());
  EXPECT_EQ("b1 release", dispatch_all());
}

TEST_F(CapAckExtended, CapReleaseStaysBehindMessagesAboutItsInode)
{
  burst(1);
  receive("flush", flush(A));
  receive("release", release({A}));
  revoke(A);
  EXPECT_EQ("flush! release.0! b0 release", dispatch_all());
  e.retain_revokes({});

  // The client may have got a file lock with the request.
  burst(1);
  receive("setlock", request(CEPH_MDS_OP_SETFILELOCK, A));
  receive("release", release({A}));
  receive("b1", update(0x20000));
  revoke(A);
  EXPECT_EQ("b0", dispatch());
  EXPECT_EQ("setlock", dispatch());
  EXPECT_EQ("release.0! release", dispatch());
  EXPECT_EQ("b1", dispatch_all());
}

TEST_F(CapAckExtended, UpdatesOvertakeWriteRequestsOnTheSameInode)
{
  burst(1);
  receive("rename", request(CEPH_MDS_OP_RENAME, A, B));
  receive("setattr", request(CEPH_MDS_OP_SETATTR, A));
  receive("update", update(A));
  receive("flush", flush(B));
  revoke(A);
  revoke(B);
  EXPECT_EQ("update! flush! b0", dispatch());
  receive("late", flush(A));
  EXPECT_EQ("late^ rename setattr", dispatch_all());
}

TEST_F(CapAckExtended, ReleaseInARequest)
{
  // The userspace client may send no other answer.
  auto unlink = request(CEPH_MDS_OP_UNLINK, B);
  add_release(*unlink, B, "name");
  add_release(*unlink, A);
  burst(2);
  receive("unlink", unlink);
  EXPECT_EQ("b0", dispatch());
  revoke(A);
  EXPECT_EQ("unlink.1! b1", dispatch());
  EXPECT_FALSE(unlink->is_release_handled(0));
  EXPECT_TRUE(unlink->is_release_handled(1));
  // The request keeps its place.
  receive("update", update(A));
  receive("b2", update(0x20000));
  EXPECT_EQ("update^ unlink b2", dispatch_all());

  // it arrives after the revoke
  unlink = request(CEPH_MDS_OP_UNLINK, B);
  add_release(*unlink, A);
  burst(1);
  receive("unlink", unlink);
  receive("update", update(A));
  EXPECT_EQ("unlink.0! update! b0", dispatch());
  EXPECT_EQ("unlink", dispatch_all());

  // what is after it, and a cap release
  e.retain_revokes({});
  auto setattr = request(CEPH_MDS_OP_SETATTR, B);
  add_release(*setattr, A);
  burst(1);
  receive("setattr", setattr);
  receive("release", release({A}));
  revoke(A);
  EXPECT_EQ("setattr.0! release.0! b0 setattr release", dispatch_all());

  // but that not if the request changes the same inode
  e.retain_revokes({});
  setattr = request(CEPH_MDS_OP_SETATTR, A);
  add_release(*setattr, A);
  burst(1);
  receive("setattr", setattr);
  receive("release", release({A}));
  revoke(A);
  EXPECT_EQ("setattr.0! b0", dispatch());
  EXPECT_EQ("setattr", dispatch());
  EXPECT_EQ("release.0! release", dispatch_all());
}

TEST_F(CapAckExtended, OsdEpochBarrier)
{
  // A release in a request has none.  The MDS has to know that of the client's
  // other messages before somebody else gets the cap.
  for (bool in_release : {false, true}) {
    auto b = update(0x10000);
    b->osd_epoch_barrier = 7;
    receive("b", b);
    auto setattr = request(CEPH_MDS_OP_SETATTR, B);
    add_release(*setattr, A);
    receive("setattr", setattr);
    auto r = release({C});
    r->osd_epoch_barrier = in_release ? 9 : 0;
    receive("release", r);
    revoke(A);
    CapAckExpediter::EarlyItem item;
    ASSERT_TRUE(e.next_early(item));
    EXPECT_EQ(CapAckExpediter::EarlyItem::REQUEST_RELEASE, item.kind);
    EXPECT_EQ(in_release ? 9u : 7u, item.osd_epoch_barrier);
    EXPECT_FALSE(e.next_early(item));
    EXPECT_EQ("b setattr release", dispatch_all());
    e.retain_revokes({});
  }

  // also if that was queued before the rules were switched on
  for (bool in_release : {false, true}) {
    e.set_extended(false);
    ceph::ref_t<Message> b = update(0x10000);
    if (in_release) {
      auto r = release({0x10000});
      r->osd_epoch_barrier = 8;
      b = r;
    } else {
      static_cast<MClientCaps&>(*b).osd_epoch_barrier = 8;
    }
    receive("b", b);
    e.set_extended(true);
    auto setattr = request(CEPH_MDS_OP_SETATTR, B);
    add_release(*setattr, A);
    receive("setattr", setattr);
    revoke(A);
    CapAckExpediter::EarlyItem item;
    ASSERT_TRUE(e.next_early(item));
    EXPECT_EQ(8u, item.osd_epoch_barrier);
    EXPECT_EQ("b setattr", dispatch_all());
    e.retain_revokes({});
  }
}

TEST_F(CapAckExtended, AfterTheRevokeNothingIsUrgent)
{
  // An answer can be partial, so the client may have to send another one.
  burst(1);
  revoke(A);
  receive("partial", update(A));
  receive("flush", flush(A));
  EXPECT_EQ("partial! flush!", dispatch());
  EXPECT_EQ("b0", dispatch_all());
  EXPECT_EQ(1u, e.get_num_revoking());
  // Once the client has given up all that was revoked, what it sends about the
  // inode must not hold up the other clients.
  e.revoke_done(CLIENT, inodeno_t(A));
  EXPECT_EQ(0u, e.get_num_revoking());
  burst(1);
  receive("update", update(A));
  receive("release", release({A}));
  auto setattr = request(CEPH_MDS_OP_SETATTR, B);
  add_release(*setattr, A);
  receive("setattr", setattr);
  EXPECT_TRUE(high.empty());
  EXPECT_FALSE(e.has_early());
  // until the next revoke
  revoke(A, 9);
  EXPECT_EQ("update! release.0! setattr.0! b0", dispatch());
  EXPECT_EQ("release setattr", dispatch_all());
  e.retain_revokes({});

  // The same for what is queued behind the answer.
  burst(1);
  receive("answer", update(A));
  receive("flush", flush(A));
  revoke(A);
  CapAckExpediter::EarlyItem item;
  ASSERT_TRUE(e.next_early(item));
  EXPECT_EQ("answer", names[item.m.get()]);
  e.revoke_done(CLIENT, inodeno_t(A));
  EXPECT_EQ("b0 flush", dispatch_all());

  // With the basic rules the answer itself ends it.
  e.retain_revokes({});
  for (bool enabled : {true, false}) {
    e.set_enabled(enabled);
    e.set_extended(!enabled);
    burst(1);
    revoke(A);
    e.revoke_done(CLIENT, inodeno_t(A));
    EXPECT_EQ(1u, e.get_num_revoking());
    receive("answer", update(A));
    EXPECT_EQ(0u, e.get_num_revoking());
    EXPECT_EQ(enabled ? "answer^ b0" : "b0 answer", dispatch_all());
  }
}

TEST_F(CapAckExtended, RequestWithManyReleases)
{
  // The MDS can only mark so many as handled.
  constexpr unsigned MAX = MClientRequest::MAX_HANDLED_RELEASES;
  auto unlink = request(CEPH_MDS_OP_UNLINK, B);
  for (unsigned i = 0; i < MAX; i++)
    add_release(*unlink, 0x1000 + i);
  add_release(*unlink, A);
  burst(1);
  receive("unlink", unlink);
  receive("last", update(0x1000 + MAX - 1));
  receive("a", update(A));
  revoke(A);
  revoke(0x1000 + MAX - 1);
  EXPECT_EQ("unlink." + std::to_string(MAX - 1) + "! last! b0", dispatch());
  EXPECT_TRUE(unlink->is_release_handled(MAX - 1));
  EXPECT_FALSE(unlink->is_release_handled(MAX));
  EXPECT_EQ("unlink a!", dispatch_all());
}

TEST_F(CapAckExtended, WhatWaitsForItsTurn)
{
  auto msg = [](int op, unsigned flags = 0) {
    auto m = flush(A, 5, op);
    m->flags = flags;
    return m;
  };
  std::vector<std::pair<std::string, ceph::ref_t<Message>>> waits;
  waits.emplace_back("snap flush", msg(CEPH_CAP_OP_FLUSHSNAP));
  waits.emplace_back("renewal", msg(CEPH_CAP_OP_RENEW));
  waits.emplace_back("cap snap", msg(CEPH_CAP_OP_UPDATE,
				     MClientCaps::FLAG_PENDING_CAPSNAP));
  waits.emplace_back("cap snap, flush", msg(CEPH_CAP_OP_FLUSH,
					    MClientCaps::FLAG_PENDING_CAPSNAP));
  {
    auto m = msg(CEPH_CAP_OP_UPDATE);
    m->flockbl.append("x");
    waits.emplace_back("file locks", m);
  }
  {
    auto m = msg(CEPH_CAP_OP_UPDATE);
    m->head.mode = S_IFDIR | 0755;
    m->head.caps = CEPH_CAP_PIN | CEPH_CAP_DIR_CREATE;
    waits.emplace_back("directory with dir op caps", m);
  }
  for (int op : {CEPH_MDS_OP_CREATE, CEPH_MDS_OP_UNLINK}) {
    auto m = request(op, A);
    m->set_async_op();
    waits.emplace_back("async request", m);
    m = request(op, B);
    m->set_async_op();
    add_release(*m, A);
    waits.emplace_back("release in an async request", m);
    m = request(op, B);
    m->set_replayed_op();
    add_release(*m, A);
    waits.emplace_back("release in a replayed request", m);
  }

  for (const auto &[what, m] : waits) {
    burst(1);
    receive("first", flush(A));
    receive("waits", m);
    receive("behind", update(A));
    receive("b1", update(0x20000));
    revoke(A);
    EXPECT_EQ("first! b0", dispatch()) << what;
    EXPECT_EQ("", dispatch()) << what;
    EXPECT_EQ("waits", dispatch()) << what;
    // now nothing is in its way
    EXPECT_EQ("behind!", dispatch()) << what;
    EXPECT_EQ("b1", dispatch_all()) << what;
    e.retain_revokes({});
  }
}

TEST_F(CapAckExtended, WhatDoesNotWait)
{
  std::vector<std::pair<std::string, ceph::ref_t<Message>>> cases;
  cases.emplace_back("flush for fsync", flush(A, 5, CEPH_CAP_OP_FLUSH));
  {
    auto m = flush(A, 5, CEPH_CAP_OP_FLUSH);
    m->flags = MClientCaps::FLAG_SYNC;
    cases.emplace_back("flush for fsync, wait for it", m);
  }
  {
    auto m = flush(A);
    m->flags = MClientCaps::FLAG_SYNC;
    cases.emplace_back("flush with the sync flag", m);
  }
  {
    auto m = flush(A);
    m->head.mode = S_IFDIR | 0755;
    cases.emplace_back("flush of a directory", m);
  }
  {
    auto m = update(A);
    m->head.mode = S_IFDIR | 0755;
    m->head.caps = CEPH_CAP_PIN | CEPH_CAP_DIR_CREATE;
    cases.emplace_back("directory with dir op caps, nothing dirty", m);
  }
  {
    auto m = flush(A);
    m->head.mode = S_IFREG | 0644;
    m->head.caps = CEPH_CAP_PIN | CEPH_CAP_ANY_DIR_OPS | CEPH_CAP_FILE_EXCL;
    cases.emplace_back("flush of a file with exclusive caps", m);
  }
  for (const auto &[what, m] : cases) {
    burst(1);
    // these say nothing about the caps on A
    receive("getattr", request(CEPH_MDS_OP_GETATTR, A));
    receive("lookup", request(CEPH_MDS_OP_LOOKUP, A));
    receive("lease", lease(CEPH_MDS_LEASE_RENEW, A, "name"));
    receive("early", m);
    revoke(A);
    EXPECT_EQ("early! b0", dispatch()) << what;
    EXPECT_EQ("getattr lookup lease", dispatch_all()) << what;
    e.retain_revokes({});
  }
}

TEST_F(CapAckExtended, SyncFlag)
{
  // When such an update has its turn, the MDS flushes its journal again.  So it
  // has to keep its place in the queue.
  auto m = flush(A);
  m->flags = MClientCaps::FLAG_SYNC;
  EXPECT_TRUE(CapAckExpediter::is_sync_update(*m));
  burst(1);
  revoke(A);
  receive("sync", m);
  receive("behind", flush(A));
  receive("b1", update(0x20000));
  EXPECT_TRUE(high.empty());
  EXPECT_EQ("sync! behind! b0", dispatch());
  EXPECT_EQ(m, normal.front());
  // the next one does not have to wait for that
  receive("later", flush(A));
  EXPECT_EQ("later^ b1", dispatch_all());

  // an fsync() waits only for its own flush
  m = flush(A, 5, CEPH_CAP_OP_FLUSH);
  m->flags = MClientCaps::FLAG_SYNC;
  EXPECT_FALSE(CapAckExpediter::is_sync_update(*m));
  burst(1);
  receive("fsync", m);
  EXPECT_EQ("fsync^ b0", dispatch_all());

  EXPECT_FALSE(CapAckExpediter::is_sync_update(*flush(A)));
  EXPECT_FALSE(CapAckExpediter::is_sync_update(*release({A})));
}

TEST_F(CapAckExtended, ClientsAreSeparate)
{
  burst(2);
  receive("flush", flush(A));
  receive("other", update(A, 5, OTHER_CLIENT));
  // of the other client
  burst(1, OTHER_CLIENT);
  receive("other release", release({A}, OTHER_CLIENT));
  revoke(A, 5, OTHER_CLIENT);
  EXPECT_EQ("other! other release.0! b0", dispatch());
  EXPECT_EQ("b1 flush b0 other release", dispatch_all());
}

TEST_F(CapAckExtended, LeaseAnswers)
{
  for (int action : {CEPH_MDS_LEASE_REVOKE_ACK, CEPH_MDS_LEASE_RELEASE}) {
    burst(1);
    // neither the directory's caps nor another dentry matter
    receive("dir", flush(A));
    auto unlink = request(CEPH_MDS_OP_UNLINK, A);
    add_release(*unlink, A, "other name");
    receive("unlink", unlink);
    receive("answer", lease(action, A, "name"));
    EXPECT_EQ("answer^ b0 dir unlink", dispatch_all());

    // a request that releases the same lease does
    unlink = request(CEPH_MDS_OP_UNLINK, A);
    add_release(*unlink, A, "name");
    receive("unlink", unlink);
    receive("answer", lease(action, A, "name"));
    EXPECT_EQ("unlink answer", dispatch_all());

    // until it was handled
    receive("unlink", unlink);
    burst(1);
    EXPECT_EQ("unlink", dispatch());
    receive("answer", lease(action, A, "name"));
    EXPECT_EQ("answer^ b0", dispatch_all());

    // nothing to overtake
    receive("answer", lease(action, A, "name"));
    EXPECT_FALSE(expedited(normal.back()));
    EXPECT_EQ("answer", dispatch_all());
  }
  burst(1);
  receive("renewal", lease(CEPH_MDS_LEASE_RENEW, A, "name"));
  e.set_extended(false);
  receive("answer", lease(CEPH_MDS_LEASE_REVOKE_ACK, A, "name"));
  EXPECT_EQ("b0 renewal answer", dispatch_all());
}

TEST_F(CapAckExtended, SwitchedOnBehindALongQueue)
{
  // The messages from before are not listed.  They must not be searched for
  // among all that arrived later: this took seconds.
  constexpr int num = 100000;
  e.set_extended(false);
  burst(num);
  e.set_extended(true);
  burst(num);
  revoke(A);
  receive("flush", flush(A));
  EXPECT_EQ(1u, high.size());
  auto cpu_time = [] {
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
  };
  const double start = cpu_time();
  for (int i = 0; i < num; ++i)
    dispatch();
  const double before = cpu_time() - start;
  for (int i = 0; i < num; ++i)
    dispatch();
  const double after = cpu_time() - start - before;
  EXPECT_LT(before, 10 * after + 0.1);
  EXPECT_EQ(1u, normal.size());
  EXPECT_EQ(1u, e.get_num_queued());
  EXPECT_EQ("b" + std::to_string(num - 1), dispatch_all());
}

TEST_F(CapAckExtended, SwitchedOnWhileMessagesAreQueued)
{
  // What was queued before is only counted per inode.
  e.set_extended(false);
  burst(2);
  receive("old", flush(A));
  e.set_extended(true);
  revoke(A);
  revoke(B);
  // It does not matter for other inodes.
  receive("b", flush(B));
  EXPECT_EQ("b^", dispatch());
  receive("release", release({C}));
  revoke(C);
  // What is about the same inode has to wait for it.
  receive("a", flush(A));
  EXPECT_EQ("release.0! b0", dispatch());
  EXPECT_EQ("b1", dispatch());
  // A request that is queued may release the lease.
  receive("lease", lease(CEPH_MDS_LEASE_REVOKE_ACK, A, "name"));
  EXPECT_FALSE(expedited(normal.back()));
  receive("other lease", lease(CEPH_MDS_LEASE_REVOKE_ACK, B, "name"));
  EXPECT_EQ("other lease^", dispatch());
  receive("a 2", update(A));
  EXPECT_EQ("old", dispatch());
  EXPECT_EQ("a! a 2! release", dispatch());
  EXPECT_EQ("lease", dispatch_all());
}

TEST_F(CapAckExtended, SwitchedOffWhileMessagesAreQueued)
{
  burst(2);
  receive("a", flush(A));
  receive("b", flush(B));
  revoke(A);
  EXPECT_EQ("a! b0", dispatch());
  e.set_extended(false);
  EXPECT_TRUE(e.may_be_extended());
  // now the basic rules apply
  revoke(B);
  revoke(C);
  receive("b 2", update(B));
  receive("c", update(C));
  // only the first answer to a revoke
  receive("c 2", update(C));
  EXPECT_EQ("c^", dispatch());
  receive("c 3", update(C));
  EXPECT_EQ("b1 b b 2 c 2 c 3", dispatch_all());
  EXPECT_FALSE(e.may_be_extended());
  burst(1);
  revoke(C);
  receive("c", update(C));
  EXPECT_EQ("c^ b0", dispatch_all());

  // The basic rules do not let an answer overtake a request that writes, or
  // anything else about the inode that is queued, even if it was handled.
  e.retain_revokes({});
  e.set_extended(true);
  burst(1);
  receive("setattr", request(CEPH_MDS_OP_SETATTR, A));
  receive("b", update(B));
  revoke(B);
  EXPECT_EQ("b! b0", dispatch());
  e.set_extended(false);
  revoke(A);
  receive("a", update(A));
  receive("b 2", update(B));
  EXPECT_EQ("setattr a b 2", dispatch_all());
  EXPECT_FALSE(e.may_be_extended());

  // Only a plain answer is moved, and only the first message that is one.
  e.retain_revokes({});
  e.set_extended(true);
  burst(1);
  receive("b", update(B));
  e.set_extended(false);
  revoke(A);
  revoke(C);
  receive("a", update(A, 4));
  receive("c", flush(C));
  receive("c 2", update(C));
  EXPECT_TRUE(high.empty());
  EXPECT_EQ(1u, e.get_num_revoking());
  EXPECT_EQ("b0 b a c c 2", dispatch_all());

  // It does not overtake what was queued before the lists.
  e.retain_revokes({});
  burst(1);
  receive("old", update(A));
  e.set_extended(true);
  receive("b", update(B));
  e.set_extended(false);
  EXPECT_TRUE(e.may_be_extended());
  revoke(A);
  receive("a", update(A));
  EXPECT_EQ("b0 old b a", dispatch_all());

  // The lists go away with the last message in them, although others are
  // queued from before the rules were switched on.
  burst(1);
  receive("old", update(A));
  e.set_extended(true);
  revoke(B);
  receive("b", flush(B));
  EXPECT_EQ("b^", dispatch());
  EXPECT_EQ(1u, e.get_num_connections());
  e.set_extended(false);
  EXPECT_FALSE(e.may_be_extended());
  EXPECT_EQ("b0 old", dispatch_all());

  // and with them off, nothing is moved
  e.retain_revokes({});
  e.set_extended(true);
  burst(1);
  receive("a", flush(A));
  e.set_enabled(false);
  revoke(A);
  revoke(C);
  receive("c", update(C));
  receive("release", release({A}));
  EXPECT_EQ("b0 a c release", dispatch_all());
}

TEST_F(CapAckExtended, SwitchedOffWhileSomethingIsNoted)
{
  burst(1);
  receive("flush 1", flush(A));
  revoke(A);
  e.set_extended(false);
  EXPECT_EQ("flush 1! b0", dispatch_all());

  // The basic rules take the next update for the answer.
  e.retain_revokes({});
  e.set_extended(true);
  burst(1);
  receive("flush 1", flush(A));
  revoke(A);
  e.set_extended(false);
  receive("flush 2", flush(A));
  EXPECT_EQ("b0 flush 1 flush 2", dispatch_all());
}

TEST_F(CapAckExtended, NotedInodeWithAnotherList)
{
  // A message is dispatched, and nothing was handled early before.
  receive("first", flush(A));
  revoke(A);
  auto first = normal.front();
  normal.pop_front();
  EXPECT_FALSE(e.dispatched(first));
  EXPECT_EQ(0u, e.get_num_connections());
  EXPECT_TRUE(e.has_early());
  // The inode is still noted, but what is in its list now must not go first.
  e.set_extended(false);
  receive("old", flush(A));
  e.set_extended(true);
  receive("new", flush(A));
  revoke(A);
  EXPECT_EQ("old", dispatch());
  EXPECT_EQ("new!", dispatch());
  EXPECT_EQ("", dispatch_all());
}

TEST_F(CapAckExtended, NotedMessageWhoseTurnComesFirst)
{
  // The MDS cannot handle anything early for a while.
  burst(1);
  receive("flush 1", flush(A));
  receive("flush 2", flush(A));
  revoke(A);
  EXPECT_FALSE(e.dispatched(normal[0]));
  EXPECT_FALSE(e.dispatched(normal[1]));
  normal.erase(normal.begin(), normal.begin() + 2);
  EXPECT_TRUE(e.has_early());
  EXPECT_EQ("flush 2!", dispatch());
  EXPECT_FALSE(e.has_early());
  EXPECT_EQ("", dispatch_all());
}

TEST_F(CapAckExtended, PeerResetsTheConnection)
{
  // The messenger drops what was queued, and the numbers start again.
  burst(3);
  receive("snap flush", flush(A, 5, CEPH_CAP_OP_FLUSHSNAP));
  revoke(A);
  auto old = normal.front();
  normal.clear();
  queues.clear();
  EXPECT_EQ(4u, e.get_num_queued());
  receive("b0", update(0x20000));
  receive("flush", flush(A));
  EXPECT_EQ(2u, e.get_num_queued());
  // a message that was taken from the queue before
  EXPECT_FALSE(e.dispatched(old));
  EXPECT_EQ(2u, e.get_num_queued());
  EXPECT_EQ("flush^", dispatch());
  EXPECT_EQ(1u, e.get_num_queued());
  EXPECT_EQ("b0", dispatch_all());

  // also if only messages from before the rules were switched on are queued
  e.retain_revokes({});
  e.set_extended(false);
  burst(1);
  receive("old", flush(A));
  e.set_extended(true);
  revoke(B);
  receive("b", flush(B));
  EXPECT_EQ("b^", dispatch());
  normal.clear();
  queues.clear();
  revoke(A);
  burst(1);
  receive("flush", flush(A));
  EXPECT_EQ("flush^ b0", dispatch_all());

  // The basic rules do not look at the numbers, and the counts stay.  When the
  // extended ones apply again, the numbers from before say nothing.
  e.retain_revokes({});
  e.set_extended(false);
  receive("dropped", update(C));
  e.set_extended(true);
  revoke(B);
  receive("b", flush(B));
  EXPECT_EQ("b^", dispatch());
  e.set_extended(false);
  normal.clear();
  queues.clear();
  receive("old", flush(A));
  e.set_extended(true);
  revoke(A);
  receive("flush", flush(A));
  EXPECT_TRUE(high.empty());
  EXPECT_EQ("old", dispatch());
  EXPECT_EQ("flush!", dispatch());
  EXPECT_EQ(1u, e.get_num_queued());
  e.connection_closed(connection_of(CLIENT).get());
  EXPECT_EQ(0u, e.get_num_queued());
}

TEST_F(CapAckExtended, FirstMessageAfterAReset)
{
  auto session = [this](int op) {
    auto m = ceph::make_message<MClientSession>(op, 1);
    set_sender(*m, CLIENT);
    m->set_priority(CEPH_MSG_PRIO_DEFAULT);
    m->set_seq(++queues[m->get_connection().get()].seq);
    e.preprocess(m);
    return expedited(m);
  };
  auto reset = [this] {
    normal.clear();
    queues.clear();
  };

  // It can have the same number as the last one before.
  receive("snap flush", flush(A, 5, CEPH_CAP_OP_FLUSHSNAP));
  revoke(A);
  reset();
  burst(1);
  receive("flush", flush(A));
  EXPECT_EQ("flush^ b0", dispatch_all());

  // It is not about an inode.  The next one may have a higher number than the
  // last one before.
  burst(1);
  receive("snap flush", flush(A, 5, CEPH_CAP_OP_FLUSHSNAP));
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_FLUSH_MDLOG));
  EXPECT_TRUE(session(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_EQ(2u, e.get_num_queued());
  reset();
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_OPEN));
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_RENEWCAPS));
  burst(1);
  receive("flush", flush(A));
  EXPECT_EQ("flush^ b0", dispatch_all());

  // Only a message from before the rules were switched on was queued, and the
  // dispatch thread has it already.  It is not taken for a new one.
  e.retain_revokes({});
  e.set_extended(false);
  receive("old", update(A));
  e.set_extended(true);
  revoke(B);
  receive("b", flush(B));
  EXPECT_EQ("b^", dispatch());
  EXPECT_EQ(1u, e.get_num_queued());
  auto old = normal.front();
  reset();
  EXPECT_FALSE(session(CEPH_SESSION_REQUEST_OPEN));
  EXPECT_EQ(0u, e.get_num_queued());
  e.set_extended(false);
  receive("new", update(A));
  EXPECT_FALSE(e.dispatched(old));
  EXPECT_EQ(1u, e.get_num_queued());
  EXPECT_EQ("new", dispatch_all());
}

TEST_F(CapAckExtended, PeerResetsWhileSomethingIsNoted)
{
  burst(1);
  receive("flush", flush(A));
  revoke(A);
  EXPECT_TRUE(e.has_early());
  normal.clear();
  queues.clear();
  receive("b0", update(0x20000));
  receive("snap flush", flush(A, 5, CEPH_CAP_OP_FLUSHSNAP));
  receive("release", release({A}));
  // There is nothing to handle yet for what was noted before.  When there is,
  // it is noted again.
  EXPECT_EQ("b0", dispatch());
  EXPECT_FALSE(e.has_early());
  EXPECT_EQ("snap flush", dispatch());
  EXPECT_EQ("release.0! release", dispatch());
  EXPECT_EQ("", dispatch_all());
}

TEST_F(CapAckExtended, ConnectionIsClosed)
{
  auto con = new_connection();
  auto m = caps_msg(inodeno_t(A), 5, CEPH_CAP_OP_UPDATE, 0, CLIENT, con);
  std::weak_ptr<int> alive;
  {
    receive("update", m);
    receive("release", release({A}));  // on the other connection
    auto r = release({A, B, C});
    r->set_connection(con);
    receive("closed release", r);
  }
  EXPECT_EQ(2u, e.get_num_connections());
  EXPECT_TRUE(e.may_be_extended());
  // the messages are still queued
  e.trim_connections();
  EXPECT_EQ(2u, e.get_num_connections());
  // the messenger drops them
  normal.erase(normal.begin());
  normal.pop_back();
  m.reset();
  e.trim_connections();
  EXPECT_EQ(2u, e.get_num_connections());
  // and the connection
  EXPECT_EQ(3, con->get_nref() - 1);
  con.reset();
  e.trim_connections();
  EXPECT_EQ(1u, e.get_num_connections());
  EXPECT_EQ("release", dispatch_all());
}

TEST_F(CapAckExtended, ConnectionIsForgottenBeforeItsLastMessage)
{
  // The dispatch thread has taken a message from the queue and waits for the
  // tick to finish.  The message was handled already.
  auto con = new_connection();
  receive("b0", caps_msg(inodeno_t(0x10000), 1, CEPH_CAP_OP_UPDATE, 0, CLIENT,
			 con));
  receive("flush", caps_msg(inodeno_t(A), 5, CEPH_CAP_OP_UPDATE,
			    CEPH_CAP_FILE_WR, CLIENT, con));
  revoke(A);
  EXPECT_EQ("flush! b0", dispatch());
  auto last = normal.front();
  normal.clear();
  con.reset();
  e.trim_connections();
  EXPECT_EQ(0u, e.get_num_connections());
  EXPECT_TRUE(e.dispatched(last));
}

TEST_F(CapAckExtended, ConnectionIsMarkedDown)
{
  // The MDS closes it, for example to evict the client.  The messenger drops
  // what is queued, and nothing should keep that in memory.
  for (bool extended : {false, true}) {
    e.set_extended(extended);
    auto con = new_connection();
    receive("b0", caps_msg(inodeno_t(0x10000), 1, CEPH_CAP_OP_UPDATE, 0,
			   CLIENT, con));
    receive("b1", caps_msg(inodeno_t(0x10001), 1, CEPH_CAP_OP_UPDATE, 0,
			   CLIENT, con));
    receive("flush", caps_msg(inodeno_t(A), 5, CEPH_CAP_OP_UPDATE,
			      CEPH_CAP_FILE_WR, CLIENT, con));
    revoke(A);
    // the dispatch thread has this one
    auto last = normal.front();
    normal.clear();
    e.connection_closed(con.get());
    EXPECT_EQ(0u, e.get_num_connections());
    EXPECT_EQ("", dispatch());
    EXPECT_FALSE(e.dispatched(last));
    last.reset();
    EXPECT_EQ(1, con->get_nref());
    e.connection_closed(con.get());
    e.retain_revokes({});
  }
}

TEST_F(CapAckExtended, WhatWasNotedOfAClosedConnectionIsForgotten)
{
  auto con = new_connection();
  receive("b0", caps_msg(inodeno_t(0x10000), 1, CEPH_CAP_OP_UPDATE, 0, CLIENT,
			 con));
  receive("flush", caps_msg(inodeno_t(A), 5, CEPH_CAP_OP_UPDATE,
			    CEPH_CAP_FILE_WR, CLIENT, con));
  revoke(A);
  normal.clear();
  e.trim_connections();
  EXPECT_EQ(1u, e.get_num_connections());
  con.reset();
  e.trim_connections();
  EXPECT_EQ(0u, e.get_num_connections());
  // also if the option is switched off right then
  e.set_extended(false);
  EXPECT_TRUE(e.may_be_extended());
  EXPECT_EQ("", dispatch());
  EXPECT_FALSE(e.may_be_extended());
}

TEST_F(CapAckExtended, RenewalOvertakesWhatIsQueued)
{
  receive("renewal", session_msg(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_FALSE(expedited(normal.back()));
  EXPECT_EQ("renewal", dispatch_all());

  burst(2);
  receive("renewal", session_msg(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_TRUE(expedited(high.back()));
  EXPECT_EQ("renewal^ b0 b1", dispatch_all());

  // also what was handled early and is still queued
  burst(1, OTHER_CLIENT);
  burst(1);
  receive("flush", flush(A));
  revoke(A);
  EXPECT_EQ("flush! b0", dispatch());
  EXPECT_EQ("b0", dispatch());
  receive("renewal", session_msg(CEPH_SESSION_REQUEST_RENEWCAPS));
  EXPECT_TRUE(expedited(high.back()));
  EXPECT_EQ("renewal^", dispatch_all());
}

TEST_F(CapAckExtended, RevokeIsLookedUpOnTheLatestConnection)
{
  // the client has a new session; what is left of the old one is not touched
  auto con = new_connection();
  auto m = caps_msg(inodeno_t(A), 5, CEPH_CAP_OP_UPDATE, CEPH_CAP_FILE_WR,
		    CLIENT, con);
  receive("old", m);
  burst(1);
  receive("new", flush(A));
  revoke(A);
  EXPECT_EQ("new! old", dispatch());
  // also when nothing is queued on the old one any more
  EXPECT_EQ(1u, e.get_num_connections());
  receive("new 2", flush(B));
  revoke(B);
  EXPECT_EQ("new 2! b0", dispatch_all());
}

TEST_F(CapAckExtended, ManyMessagesAboutOneInode)
{
  burst(1);
  std::string first, rest;
  for (int i = 0; i < 300; i++) {
    receive("f" + std::to_string(i), flush(A));
    (i < 256 ? first : rest) += "f" + std::to_string(i) +
      (i < 256 ? "! " : " ");
  }
  revoke(A);
  // one that is not in the list has to wait
  const auto kept = perf_counter("kept_in_order");
  receive("f300", flush(A));
  EXPECT_EQ(kept + 1, perf_counter("kept_in_order"));
  rest += "f300 ";
  EXPECT_EQ(first + "b0", dispatch());
  // Those that were handled leave the list, but further ones have to stay
  // behind those that are not in it.
  for (int i = 0; i < 256; i++)
    EXPECT_EQ("", dispatch());
  EXPECT_EQ("f256", dispatch());
  receive("last", flush(A));
  EXPECT_EQ(rest.substr(5) + "last", dispatch_all());
  // they leave nothing behind while something else is queued
  e.retain_revokes({});
  for (int i = 0; i < 300; i++)
    receive("f", flush(A));
  receive("b0", update(0x10000));
  for (int i = 0; i < 300; i++)
    EXPECT_EQ("f", dispatch());
  EXPECT_EQ(1u, e.get_num_queued());
  EXPECT_EQ("b0", dispatch_all());
  revoke(A);
  receive("b0", update(0x10000));
  receive("next", flush(A));
  EXPECT_EQ("next^ b0", dispatch_all());

  // The same after the rules were switched off.
  e.retain_revokes({});
  rest.clear();
  for (int i = 0; i < 300; i++) {
    receive("f" + std::to_string(i), flush(A));
    if (i >= 256)
      rest += "f" + std::to_string(i) + " ";
  }
  for (int i = 0; i < 256; i++)
    EXPECT_EQ("f" + std::to_string(i), dispatch());
  e.set_extended(false);
  revoke(A);
  receive("answer", update(A));
  EXPECT_TRUE(high.empty());
  EXPECT_EQ(rest + "answer", dispatch_all());
}

TEST_F(CapAckExtended, OthersOvertakeAsWell)
{
  // Only messages with a high priority are left.
  burst(1);
  auto taken = normal.front();
  normal.pop_front();
  revoke(A);
  revoke(B);
  receive("a", flush(A));
  receive("b", flush(B));
  EXPECT_FALSE(e.dispatched(taken));
  e.retain_revokes({});
  receive("a 2", flush(A));
  revoke(A);
  EXPECT_EQ("a! a 2!", dispatch());
  EXPECT_EQ("b^", dispatch_all());

  // The client itself has chosen a high priority.  That does not matter for
  // what was queued before the rules were switched on.
  e.retain_revokes({});
  e.set_extended(false);
  receive("old", flush(A));
  e.set_extended(true);
  auto urgent = flush(A);
  urgent->set_priority(CEPH_MSG_PRIO_HIGH);
  receive("urgent", urgent);
  EXPECT_EQ("urgent^", dispatch());
  revoke(A);
  receive("answer", update(A));
  EXPECT_TRUE(high.empty());
  EXPECT_EQ("old answer!", dispatch_all());
}

TEST_F(CapAckExtended, PerfCounters)
{
  std::map<std::string, uint64_t> expected;
  auto check = [&](const std::string &what) {
    for (auto name : {"expedited", "kept_in_order", "renewals_expedited",
		      "flushes_expedited", "cap_releases_expedited",
		      "cap_releases_kept_in_order",
		      "request_releases_expedited", "lease_answers_expedited",
		      "lease_answers_kept_in_order", "queued_inodes",
		      "revokes"})
      EXPECT_EQ(expected[name], perf_counter(name)) << name << ": " << what;
  };
  check("start");

  burst(1);
  revoke(A);
  receive("answer", update(A));
  expected["expedited"] = 1;
  check("an answer is moved ahead");
  revoke(B);
  receive("flush", flush(B, 4));
  expected["expedited"] = 2;
  expected["flushes_expedited"] = 1;
  check("a flush from before the revoke, too");
  receive("flush 2", flush(B));
  dispatch();
  expected["expedited"] = 3;
  expected["flushes_expedited"] = 2;
  check("one is handled early, the one that was moved is not counted twice");
  dispatch_all();
  e.retain_revokes({});

  burst(1);
  receive("snap flush", flush(A, 5, CEPH_CAP_OP_FLUSHSNAP));
  receive("setattr", request(CEPH_MDS_OP_SETATTR, B));
  revoke(A);
  revoke(B);
  receive("update", update(A, 4));
  check("an update that is not an answer waits");
  receive("answer", update(A));
  expected["kept_in_order"] = 1;
  check("an answer waits");
  receive("release", release({A, B, C}));
  expected["cap_releases_kept_in_order"] = 2;
  check("releases wait");
  receive("release 2", release({C}));
  revoke(C);
  dispatch();
  expected["cap_releases_expedited"] = 2;
  check("releases are handled early");
  auto rename = request(CEPH_MDS_OP_RENAME, 0x400, 0x500);
  add_release(*rename, 0x600);
  receive("rename", rename);
  revoke(0x600);
  dispatch();
  expected["request_releases_expedited"] = 1;
  check("a release in a request is handled early");
  dispatch_all();
  expected["expedited"] = 5;
  expected["cap_releases_expedited"] = 4;
  check("what waited comes right after what it waited for");
  e.retain_revokes({});

  auto unlink = request(CEPH_MDS_OP_UNLINK, A);
  add_release(*unlink, A, "a");
  receive("unlink", unlink);
  receive("lease a", lease(CEPH_MDS_LEASE_REVOKE_ACK, A, "a"));
  expected["lease_answers_kept_in_order"] = 1;
  check("a lease answer waits");
  receive("lease b", lease(CEPH_MDS_LEASE_REVOKE_ACK, A, "b"));
  expected["lease_answers_expedited"] = 1;
  check("a lease answer is moved ahead");
  auto renewal = ceph::make_message<MClientSession>(
    CEPH_SESSION_REQUEST_RENEWCAPS, 1);
  set_sender(*renewal, CLIENT);
  receive("renewal", renewal);
  expected["renewals_expedited"] = 1;
  check("a renewal is moved ahead");

  burst(2);
  revoke(C);
  e.trim_connections();
  expected["queued_inodes"] = 3;
  expected["revokes"] = 1;
  check("what is on record");
  dispatch_all();
  e.retain_revokes({});
  e.trim_connections();
  expected["queued_inodes"] = expected["revokes"] = 0;
  check("nothing is on record");
}

/*
 * Random messages, revokes, resets and options.  Whatever happens, the
 * messages of a client about one inode are handled in their order, each one
 * once, except that updates may overtake requests that write.  And while a
 * revoke is not answered, nothing is left in the queue that could be handled.
 */
class CapAckRandom : public CapAckExtended,
		     public ::testing::WithParamInterface<bool> {
protected:
  enum Kind {
    UPDATE, RELEASE, REQUEST_RELEASE, WRITE_PATH,
    LEASE_ANSWER, LEASE_RELEASE,
    OTHER
  };
  struct Item {
    const Message *m;
    Kind kind;
    uint32_t index;
    bool done = false;

    // whether a later item may be handled before this one
    bool may_be_overtaken(const Item &by) const {
      switch (kind) {
      case WRITE_PATH:
	return by.kind == REQUEST_RELEASE || by.kind == UPDATE;
      case LEASE_ANSWER:
	return true;
      default:
	return false;
      }
    }
  };
  // Leases are about a dentry, so they have a list of their own.
  static constexpr uint64_t DENTRY = 1ull << 32;
  struct Peer {
    ConnectionRef con;
    std::map<uint64_t, std::vector<Item>> inos;
    std::deque<const Message*> queue;
    std::set<const Message*> early;
  };
  std::mt19937 rng{42};
  std::vector<Peer> peers{3};
  std::set<std::pair<int, uint64_t>> revokes;
  int num_inos = 6;
  int num_kinds = 12;
  uint64_t num_early = 0, num_ahead = 0;

  int rnd(int n) { return int(rng() % n); }
  uint64_t rnd_ino() { return 0x100 + rnd(num_inos); }

  void send(int p) {
    auto &peer = peers[p];
    std::vector<std::pair<uint64_t, Item>> items;
    ceph::ref_t<Message> m;
    auto add = [&](uint64_t ino, Kind kind, uint32_t index = 0) {
      items.push_back({ino, Item{nullptr, kind, index}});
    };
    const uint64_t ino = rnd_ino();
    switch (rnd(num_kinds)) {
    case 0:
    case 1:
    case 2:
      m = update(ino);
      add(ino, UPDATE);
      break;
    case 3:
    case 4:
      {
	auto f = flush(ino, 5, rnd(2) ? CEPH_CAP_OP_UPDATE : CEPH_CAP_OP_FLUSH);
	if (rnd(3) == 0)
	  f->flags = MClientCaps::FLAG_SYNC;
	m = f;
      }
      add(ino, UPDATE);
      break;
    case 5:
      m = flush(ino, 5, CEPH_CAP_OP_FLUSHSNAP);
      add(ino, OTHER);
      break;
    case 6:
    case 7:
      {
	std::vector<uint64_t> inos;
	for (int i = 0; i < 1 + rnd(3); i++) {
	  inos.push_back(rnd_ino());
	  add(inos.back(), RELEASE, i);
	}
	m = release(inos);
      }
      break;
    case 8:
      m = request(CEPH_MDS_OP_LOOKUP, ino);
      break;
    case 9:
      m = lease(CEPH_MDS_LEASE_REVOKE_ACK, ino, "name");
      add(ino | DENTRY, LEASE_ANSWER);
      break;
    default:
      {
	const uint64_t ino2 = rnd_ino();
	auto req = request(CEPH_MDS_OP_RENAME, ino, ino2);
	const bool async = rnd(6) == 0;
	if (async)
	  req->set_async_op();
	for (int i = 0; i < rnd(3); i++) {
	  const uint64_t r = rnd_ino();
	  const bool dname = rnd(2);
	  add_release(*req, r, dname ? "name" : "");
	  add(r, async ? OTHER : REQUEST_RELEASE, i);
	  if (dname)
	    add(r | DENTRY, LEASE_RELEASE, i);
	}
	add(ino, async ? OTHER : WRITE_PATH);
	add(ino2, async ? OTHER : WRITE_PATH);
	m = req;
      }
    }
    m->set_src(entity_name_t::CLIENT(p));
    m->set_connection(peer.con);
    for (auto &[ino, item] : items) {
      item.m = m.get();
      peer.inos[ino].push_back(item);
    }
    peer.queue.push_back(m.get());
    receive("", m);
    num_ahead += expedited(m);
    ASSERT_FALSE(expedited(m) && CapAckExpediter::is_sync_update(*m));
  }

  void handle(int p, uint64_t ino, const Message *m, Kind kind,
	      uint32_t index) {
    auto &items = peers[p].inos[ino];
    auto it = std::find_if(items.begin(), items.end(), [&](const Item &i) {
	return i.m == m && i.kind == kind && i.index == index && !i.done;
    });
    ASSERT_NE(items.end(), it) << "kind " << kind << " is handled twice";
    for (auto i = items.begin(); i != it; ++i) {
      ASSERT_TRUE(i->done || i->may_be_overtaken(*it))
	<< "kind " << kind << " overtakes kind " << i->kind;
    }
    it->done = true;
  }

  // the messages in m that are handled when its turn comes
  void handle_all(int p, const Message *m) {
    for (auto &[ino, items] : peers[p].inos) {
      for (size_t i = 0; i < items.size(); i++) {
	if (items[i].m != m)
	  continue;
	const auto item = items[i];
	if (item.done) {
	  // skipped (an update), marked, or harmless
	  ASSERT_TRUE(item.kind == UPDATE || item.kind == RELEASE ||
		      item.kind == REQUEST_RELEASE);
	} else {
	  ASSERT_NO_FATAL_FAILURE(handle(p, ino, m, item.kind, item.index));
	}
	if (item.kind == REQUEST_RELEASE) {
	  ASSERT_EQ(item.done, static_cast<const MClientRequest*>(m)->
		    is_release_handled(item.index));
	}
      }
    }
  }
  void forget(int p, const Message *m) {
    for (auto &[ino, items] : peers[p].inos) {
      items.erase(std::remove_if(items.begin(), items.end(),
				 [m](const Item &i) { return i.m == m; }),
		  items.end());
    }
  }

  // the Locker sends a revoke, or notices that one was answered
  void change_revoke() {
    const int p = rnd(peers.size());
    const uint64_t ino = rnd_ino();
    if (rnd(2)) {
      e.revoke_sent(p, inodeno_t(ino), 5);
      revokes.insert({p, ino});
    } else {
      e.revoke_done(p, inodeno_t(ino));
      revokes.erase({p, ino});
    }
  }

  void handle_early() {
    CapAckExpediter::EarlyItem item;
    while (e.next_early(item)) {
      ++num_early;
      auto name = names.find(item.m.get());
      ASSERT_NE(names.end(), name) << "handled after its turn";
      // It was noted before the connection was reset.  That is like a message
      // that is handled at this very moment.
      if (name->second == "dropped")
	continue;
      const int p = item.client.v;
      uint64_t ino;
      Kind kind;
      switch (item.kind) {
      case CapAckExpediter::EarlyItem::UPDATE:
	ino = static_cast<const MClientCaps&>(*item.m).get_ino().val;
	kind = UPDATE;
	peers[p].early.insert(item.m.get());
	break;
      case CapAckExpediter::EarlyItem::RELEASE:
	ino = static_cast<const MClientCapRelease&>(*item.m).
	  caps[item.index].ino;
	kind = RELEASE;
	break;
      default:
	ino = static_cast<const MClientRequest&>(*item.m).
	  releases[item.index].item.ino;
	kind = REQUEST_RELEASE;
      }
      if (!GetParam()) {
	ASSERT_TRUE(revokes.count({p, ino})) << "nobody waits for it";
      }
      ASSERT_NO_FATAL_FAILURE(handle(p, ino, item.m.get(), kind, item.index));
      while (rnd(3) == 0)
	change_revoke();
    }
  }

  // Nothing about an inode that is being revoked is left although it could be
  // handled, except for a message that is next on its connection: nothing else
  // was queued when it arrived.
  void check_nothing_waits() {
    for (const auto &[p, ino] : revokes) {
      const auto &items = peers[p].inos[ino];
      const auto &queue = peers[p].queue;
      for (auto it = items.begin(); it != items.end(); ++it) {
	if (it->done || (it->kind != UPDATE && it->kind != RELEASE &&
			 it->kind != REQUEST_RELEASE))
	  continue;
	const bool can_go = std::all_of(items.begin(), it, [&](const Item &i) {
	    return i.done || i.may_be_overtaken(*it); });
	ASSERT_TRUE(!can_go || queue.front() == it->m ||
		    CapAckExpediter::moved_ahead(*it->m))
	  << "kind " << it->kind << " waits";
	break;
      }
    }
  }

  void dispatch_one() {
    // sometimes it cannot handle anything early, or not everything
    if (rnd(4)) {
      ASSERT_NO_FATAL_FAILURE(handle_early());
      if (!GetParam()) {
	ASSERT_NO_FATAL_FAILURE(check_nothing_waits());
      }
    }
    auto &q = high.empty() ? normal : high;
    if (q.empty())
      return;
    auto m = q.front();
    q.pop_front();
    const int p = m->get_source().num();
    auto &peer = peers[p];
    ASSERT_EQ(peer.early.erase(m.get()), size_t(e.dispatched(m)));
    ASSERT_NO_FATAL_FAILURE(handle_all(p, m.get()));
    forget(p, m.get());
    peer.queue.erase(std::find(peer.queue.begin(), peer.queue.end(), m.get()));
    names.erase(m.get());
  }

  // the messenger drops what is queued
  void drop(int p, bool close) {
    auto &peer = peers[p];
    for (auto *q : {&high, &normal}) {
      for (auto it = q->begin(); it != q->end(); ) {
	if ((*it)->get_source().num() == p) {
	  names[it->get()] = "dropped";
	  it = q->erase(it);
	} else {
	  ++it;
	}
      }
    }
    queues.erase(peer.con.get());
    peer.inos.clear();
    peer.queue.clear();
    peer.early.clear();
    if (close) {
      if (rnd(2))
	e.connection_closed(peer.con.get());
      peer.con = new_connection();
    } else if (rnd(2)) {
      // The client opens a session, and sends other messages.
      auto m = ceph::make_message<MClientSession>(CEPH_SESSION_REQUEST_OPEN, 1);
      set_sender(*m, p, peer.con);
      m->set_seq(1);
      e.preprocess(m);
      queues[peer.con.get()].seq = 1 + rnd(1000);
    }
  }
};

TEST_P(CapAckRandom, OrderPerInodeIsKept)
{
  const bool toggle = GetParam();
  for (auto &peer : peers)
    peer.con = new_connection();
  for (int i = 0; i < 500000; i++) {
    const int p = rnd(peers.size());
    const int what = rnd(1000);
    if (i % 5000 == 0) {
      // more or less about the same inode
      num_inos = 1 + rnd(6);
      // Sometimes there are only updates.  They are handled early completely,
      // so that nothing else may be left of what is queued.
      num_kinds = rnd(3) ? 12 : 5;
    }
    // the queue grows and shrinks
    if (what < (i / 500 % 2 ? 330 : 480)) {
      if (high.size() + normal.size() < 200) {
	ASSERT_NO_FATAL_FAILURE(send(p));
      }
    } else if (what < 800) {
      ASSERT_NO_FATAL_FAILURE(dispatch_one()) << "step " << i;
    } else if (what < 900) {
      const uint64_t ino = rnd_ino();
      e.revoke_sent(p, inodeno_t(ino), 5);
      revokes.insert({p, ino});
    } else if (what < 940) {
      const uint64_t ino = rnd_ino();
      e.revoke_done(p, inodeno_t(ino));
      revokes.erase({p, ino});
    } else if (what < 995) {
      std::vector<std::pair<client_t, inodeno_t>> still;
      for (auto it = revokes.begin(); it != revokes.end(); ) {
	if (rnd(2)) {
	  it = revokes.erase(it);
	} else {
	  still.emplace_back(it->first, inodeno_t(it->second));
	  ++it;
	}
      }
      e.retain_revokes(still);
      e.trim_connections();
    } else if (toggle && what == 995) {
      e.set_extended(rnd(2));
      e.set_enabled(rnd(4));
    } else if (toggle && what == 996) {
      drop(p, rnd(2));
    }
  }
  while (!high.empty() || !normal.empty())
    ASSERT_NO_FATAL_FAILURE(dispatch_one());
  // the numbers of a connection start again only if there are any
  for (auto &peer : peers)
    peer.con.reset();
  e.trim_connections();
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_EQ(0u, e.get_num_connections());
  EXPECT_LT(1000u, num_early);
  EXPECT_LT(1000u, num_ahead);
}

INSTANTIATE_TEST_SUITE_P(Toggle, CapAckRandom, ::testing::Bool());

/*
 * Messenger threads, a dispatch thread and a tick at the same time, while the
 * options change.
 */
TEST(CapAckThreads, OrderPerInodeIsKept)
{
  constexpr int num_threads = 4, num_msgs = 30000, num_inos = 40;
  CapAckExpediter e(g_ceph_context);
  e.set_extended(true);
  ceph::mutex mds_lock = ceph::make_mutex("mds_lock");
  // the messenger's queue: the connections take turns
  ceph::mutex queue_lock = ceph::make_mutex("queue_lock");
  std::vector<std::deque<ceph::ref_t<Message>>> high(num_threads),
    normal(num_threads);
  std::atomic<int> running{num_threads};
  std::atomic<bool> done{false};
  std::vector<ConnectionRef> cons;
  for (int t = 0; t < num_threads; t++)
    cons.push_back(new_connection());

  std::vector<std::thread> threads;
  for (int t = 0; t < num_threads; t++) {
    threads.emplace_back([&, t] {
      std::mt19937 rng(t);
      const auto &con = cons[t];
      for (int i = 1; i <= num_msgs; i++) {
	// The number of the message is in the field for the wanted caps, and
	// for a release in that for the seq.
	const uint64_t ino = 0x100 + rng() % num_inos;
	ceph::ref_t<Message> m;
	if (rng() % 8) {
	  const int op =
	    rng() % 16 ? CEPH_CAP_OP_UPDATE : CEPH_CAP_OP_FLUSHSNAP;
	  auto caps = caps_msg(inodeno_t(ino), 5, op,
			       rng() % 2 ? CEPH_CAP_FILE_WR : 0, t, con);
	  caps->head.wanted = i;
	  m = caps;
	} else {
	  auto release = ceph::make_message<MClientCapRelease>();
	  ceph_mds_cap_item item{};
	  item.ino = ino;
	  item.seq = i;
	  release->caps.push_back(item);
	  set_sender(*release, t, con);
	  release->set_priority(CEPH_MSG_PRIO_DEFAULT);
	  m = release;
	}
	m->set_seq(i);
	e.preprocess(m);
	std::lock_guard l(queue_lock);
	(expedited(m) ? high : normal)[t].push_back(std::move(m));
      }
      --running;
    });
  }
  threads.emplace_back([&] {
    std::mt19937 rng(100);
    while (!done) {
      {
	std::lock_guard l(mds_lock);
	std::vector<std::pair<client_t, inodeno_t>> still;
	for (int i = 0; i < 20; i++)
	  still.emplace_back(rng() % num_threads, 0x100 + rng() % num_inos);
	e.retain_revokes(still);
	e.trim_connections();
      }
      if (rng() % 8 == 0)
	e.set_extended(rng() % 4);
      if (rng() % 8 == 0)
	e.set_enabled(rng() % 8);
      e.get_num_queued();
      std::this_thread::yield();
    }
  });

  // the dispatch thread
  std::map<std::pair<int, uint64_t>, uint32_t> last;
  std::set<std::pair<int, uint32_t>> early_releases;
  uint64_t num_early = 0, handled = 0;
  bool in_order = true;
  auto handle = [&](const Message &m, bool early) {
    const int client = m.get_source().num();
    uint64_t ino;
    uint32_t i;
    if (m.get_type() == CEPH_MSG_CLIENT_CAPS) {
      ino = static_cast<const MClientCaps&>(m).get_ino().val;
      i = static_cast<const MClientCaps&>(m).get_wanted();
    } else {
      ino = static_cast<const MClientCapRelease&>(m).caps[0].ino;
      i = static_cast<const MClientCapRelease&>(m).caps[0].seq;
      if (early)
	early_releases.insert({client, i});
      else if (early_releases.erase({client, i}))
	return;  // handled again with its message
    }
    auto &n = last[{client, ino}];
    if (i <= n)
      in_order = false;
    n = i;
  };
  std::mt19937 rng(200);
  for (size_t turn = 0; ; turn++) {
    ceph::ref_t<Message> m;
    {
      const bool finished = running == 0;
      std::lock_guard l(queue_lock);
      for (auto *queues : {&high, &normal}) {
	for (int t = 0; t < num_threads && !m; t++) {
	  auto &q = (*queues)[(turn + t) % num_threads];
	  if (!q.empty()) {
	    m = std::move(q.front());
	    q.pop_front();
	  }
	}
      }
      if (!m && finished)
	break;
    }
    if (!m)
      continue;
    const bool extended = e.may_be_extended();
    bool skip = false;
    if (!extended)
      skip = e.dispatched(m);
    std::lock_guard l(mds_lock);
    if (extended) {
      CapAckExpediter::EarlyItem item;
      while (e.next_early(item)) {
	handle(*item.m, true);
	++num_early;
	if (rng() % 8 == 0)
	  e.revoke_done(rng() % num_threads, 0x100 + rng() % num_inos);
	if (rng() % 8 == 0)
	  e.revoke_sent(rng() % num_threads, 0x100 + rng() % num_inos, 5);
      }
      skip = e.dispatched(m);
    }
    if (!skip)
      handle(*m, false);
    ++handled;
    if (rng() % 4 == 0)
      e.revoke_sent(rng() % num_threads, inodeno_t(0x100 + rng() % num_inos),
		    5);
  }
  done = true;
  for (auto &t : threads)
    t.join();
  EXPECT_TRUE(in_order);
  EXPECT_EQ(uint64_t(num_threads) * num_msgs, handled);
  EXPECT_LT(0u, num_early);
  // The connections are still open, so nothing was forgotten with them.
  EXPECT_EQ(0u, e.get_num_queued());
  EXPECT_EQ(0u, e.get_num_connections());
}
