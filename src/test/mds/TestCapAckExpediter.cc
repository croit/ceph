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

#include <map>

#include "gtest/gtest.h"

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
