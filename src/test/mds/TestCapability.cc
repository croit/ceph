// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/*
 * Ceph - scalable distributed file system
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation.  See file COPYING.
 *
 */

#include "include/ceph_fs.h"
#include "include/xlist.h"
#include "mds/Capability.h"
#include "mds/SessionMap.h"

#include "gtest/gtest.h"

/*
 * Tests for revoking-list bookkeeping in Capability. Locker links a cap on
 * revoking_caps and revoking_caps_by_client when it sends a revoke; the cap
 * must leave both lists once nothing is being revoked any more, or
 * Locker::caps_tick() reports a late revoke the client cannot ack.
 * See https://tracker.ceph.com/issues/82984.
 */

static constexpr int CAPS_FULL = CEPH_CAP_PIN | CEPH_CAP_AUTH_SHARED |
  CEPH_CAP_LINK_SHARED | CEPH_CAP_XATTR_SHARED | CEPH_CAP_FILE_SHARED |
  CEPH_CAP_FILE_CACHE | CEPH_CAP_FILE_RD;
static constexpr int CAPS_REVOKED = CEPH_CAP_FILE_SHARED | CEPH_CAP_FILE_RD;
static constexpr int CAPS_REDUCED = CAPS_FULL & ~CAPS_REVOKED;

class CapabilityRevoke : public ::testing::Test {
protected:
  ceph::ref_t<Session> session = ceph::make_ref<Session>(nullptr);
  xlist<Capability*> revoking_caps;
  xlist<Capability*> client_revoking_caps;
  std::unique_ptr<Capability> cap;

  void SetUp() override {
    cap = std::make_unique<Capability>(nullptr, session.get(), 1);
    cap->issue(CAPS_FULL);
  }

  void TearDown() override {
    cap->item_revoking_caps.remove_myself();
    cap->item_client_revoking_caps.remove_myself();
    cap->item_session_caps.remove_myself();
    cap.reset();
  }

  // what Locker::issue_caps() does for a CEPH_CAP_OP_REVOKE
  ceph_seq_t revoke(int caps) {
    ceph_seq_t seq = cap->issue(caps);
    EXPECT_NE(0, cap->revoking());
    revoking_caps.push_back(&cap->item_revoking_caps);
    client_revoking_caps.push_back(&cap->item_client_revoking_caps);
    return seq;
  }
};

// baseline: the client acks the revoke before anything is re-issued
TEST_F(CapabilityRevoke, AckUnlinks)
{
  ceph_seq_t seq = revoke(CAPS_REDUCED);
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());
  EXPECT_TRUE(cap->item_client_revoking_caps.is_on_list());

  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(cap->pending(), cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

// Locker::issue_caps() re-grants the revoked bits (issue() "adding bits
// only" branch) before the client's ack arrives
TEST_F(CapabilityRevoke, RegrantBeforeAckUnlinks)
{
  ceph_seq_t seq = revoke(CAPS_REDUCED);

  cap->issue(CAPS_FULL);
  EXPECT_EQ(CAPS_FULL, cap->pending());
  EXPECT_EQ(CAPS_FULL, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());

  // the late ack for the revoke must not change that
  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(CAPS_FULL, cap->pending());
  EXPECT_EQ(CAPS_FULL, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

// CInode::encode_inodestat() re-grants the revoked bits in a reply
// (issue_norevoke()) before the client's ack arrives
TEST_F(CapabilityRevoke, NorevokeRegrantBeforeAckUnlinks)
{
  ceph_seq_t seq = revoke(CAPS_REDUCED);

  cap->issue_norevoke(CAPS_FULL);
  EXPECT_EQ(CAPS_FULL, cap->pending());
  EXPECT_EQ(CAPS_FULL, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());

  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(CAPS_FULL, cap->pending());
  EXPECT_EQ(CAPS_FULL, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

// re-granting only part of the revoked bits leaves the revoke in progress
TEST_F(CapabilityRevoke, PartialRegrantStaysRevoking)
{
  ceph_seq_t seq = revoke(CAPS_REDUCED);

  cap->issue(CAPS_REDUCED | CEPH_CAP_FILE_SHARED);
  EXPECT_EQ(CEPH_CAP_FILE_RD, cap->revoking());
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());
  EXPECT_TRUE(cap->item_client_revoking_caps.is_on_list());

  cap->issue_norevoke(CAPS_REDUCED | CEPH_CAP_FILE_SHARED);
  EXPECT_EQ(CEPH_CAP_FILE_RD, cap->revoking());
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());
  EXPECT_TRUE(cap->item_client_revoking_caps.is_on_list());

  // the client acks the original revoke: Fr is gone, nothing left to revoke
  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(cap->pending(), cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

/*
 * An answer can be partial: the client reports that it has seen the revoke,
 * but still uses some of the caps, and it sends another one later.  Until then
 * the MDS must not take these caps for given back.
 */
static constexpr int CAP_IN_USE = CEPH_CAP_FILE_RD;

TEST_F(CapabilityRevoke, PartialAckBeforeAnotherRevoke)
{
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  // before the answer arrives, the client gets a reply and another revoke
  cap->issue_norevoke(CAPS_REDUCED);
  constexpr int CAPS_LAST = CAPS_REDUCED & ~CEPH_CAP_AUTH_SHARED;
  const ceph_seq_t last = revoke(CAPS_LAST);

  cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, 0);
  EXPECT_EQ(CAP_IN_USE | CEPH_CAP_AUTH_SHARED, cap->revoking());
  // the second one, partial as well
  cap->confirm_receipt(last, CAPS_LAST | CAP_IN_USE, 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());
  // now the client is done
  cap->confirm_receipt(last, CAPS_LAST, 0);
  EXPECT_EQ(CAPS_LAST, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

// The client sends its messages without a lock, so an older report can arrive
// after the answer.
TEST_F(CapabilityRevoke, OlderReportAfterPartialAck)
{
  const ceph_seq_t before = cap->get_last_seq();
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());

  cap->confirm_receipt(before, CAPS_FULL & cap->issued(), 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());

  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(0, cap->revoking());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
}

// The same, but the older report is from before the client had the cap.
TEST_F(CapabilityRevoke, OlderReportWithoutTheCapInUse)
{
  const ceph_seq_t before = cap->get_last_seq();
  cap->issue_norevoke(CAPS_FULL);
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());

  cap->confirm_receipt(before, CAPS_REDUCED, 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());
  EXPECT_TRUE(cap->item_revoking_caps.is_on_list());
}

// Two reports from before the revokes.  The second one supersedes the first.
TEST_F(CapabilityRevoke, ReportsBeforeTwoRevokesAndAReply)
{
  const ceph_seq_t seq = cap->get_last_seq();
  revoke(CAPS_REDUCED);
  revoke(CEPH_CAP_PIN);
  cap->confirm_receipt(seq, CAPS_FULL, 0);
  EXPECT_EQ(CAPS_FULL & ~CEPH_CAP_PIN, cap->revoking());
  cap->issue_norevoke(CAPS_REDUCED);
  // The userspace client does not answer if it has given up all that is
  // revoked before it sees that.
  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(0, cap->revoking());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
}

// The client reports the same twice while a further message is on its way.
TEST_F(CapabilityRevoke, RepeatedPartialAck)
{
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  cap->issue_norevoke(CAPS_REDUCED);
  for (int i = 0; i < 2; i++) {
    cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, 0);
    EXPECT_EQ(CAP_IN_USE, cap->revoking());
  }
  // it is done before it gets that message
  cap->confirm_receipt(seq, CAPS_REDUCED, 0);
  EXPECT_EQ(0, cap->revoking());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
}

// The client drops the cap after a partial answer, and its release crosses a
// reply that issues the cap again.  The MDS ignores the release, but no other
// answer to the revoke will come.
TEST_F(CapabilityRevoke, ReleaseAfterPartialAckCrossesNewIssue)
{
  cap->set_last_issue();
  const ceph_seq_t issue_seq = cap->get_last_issue();
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  cap->issue_norevoke(CAPS_REDUCED);
  cap->set_last_issue();

  cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, issue_seq);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());
  cap->clean_revoke_from(issue_seq);
  EXPECT_EQ(0, cap->revoking());
  EXPECT_EQ(CAPS_REDUCED, cap->issued());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}

// The client answers the first revoke in part.  Then the MDS revokes something
// else, and before the client sees that, it has given up both.  The userspace
// client does not answer the second revoke, because it has nothing to give up.
TEST_F(CapabilityRevoke, PartialAckAnswersNextRevokeInAdvance)
{
  const ceph_seq_t seq = revoke(CAPS_REDUCED);
  cap->confirm_receipt(seq, CAPS_REDUCED | CAP_IN_USE, 0);
  EXPECT_EQ(CAP_IN_USE, cap->revoking());
  constexpr int CAPS_LAST = CAPS_REDUCED & ~CEPH_CAP_AUTH_SHARED;
  revoke(CAPS_LAST);
  EXPECT_EQ(CAP_IN_USE | CEPH_CAP_AUTH_SHARED, cap->revoking());

  cap->confirm_receipt(seq, CAPS_LAST, 0);
  EXPECT_EQ(0, cap->revoking());
  EXPECT_FALSE(cap->item_revoking_caps.is_on_list());
  EXPECT_FALSE(cap->item_client_revoking_caps.is_on_list());
}
