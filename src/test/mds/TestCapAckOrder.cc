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

/*
 * A randomized model of several clients and an MDS that exchange cap
 * messages, to check that CapAckExpediter never changes the outcome.
 *
 * The clients behave like the kernel client as far as the caps of an inode
 * are concerned: they answer revokes at once, late or in parts, flush dirty
 * metadata, drop inodes and release their caps in batches, send updates on
 * their own, and embed releases in requests.  The MDS side repeats what
 * Locker does with these messages, on real Capability objects.  Its
 * messages wait in a queue like that of the messenger, and CapAckExpediter
 * decides about their order.  There are no snapshots, and one lock each for
 * the attributes of the file and of the inode.
 *
 * What a correct order guarantees is checked after every step:
 *  - the MDS never takes a cap for given back that the client still has,
 *  - so no client changes metadata that another client has cached,
 *  - every change is flushed to the MDS before another client can see the
 *    inode, no flush gets lost, and none is applied twice or late,
 * and at the end that nothing waits for ever and that both sides agree about
 * the caps that the clients hold and want.
 */

#include <array>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <random>
#include <set>

#include "gtest/gtest.h"

#include "global/global_context.h"
#include "include/ceph_fs.h"
#include "include/filepath.h"
#include "mds/CapAckExpediter.h"
#include "mds/Capability.h"
#include "mds/SessionMap.h"
#include "messages/MClientCapRelease.h"
#include "messages/MClientCaps.h"
#include "messages/MClientLease.h"
#include "messages/MClientRequest.h"
#include "msg/Connection.h"

namespace {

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

constexpr int As = CEPH_CAP_AUTH_SHARED;
constexpr int Ax = CEPH_CAP_AUTH_EXCL;
constexpr int Fs = CEPH_CAP_FILE_SHARED;
constexpr int Fx = CEPH_CAP_FILE_EXCL;
constexpr int Fr = CEPH_CAP_FILE_RD;
constexpr int Fc = CEPH_CAP_FILE_CACHE;
constexpr int Fw = CEPH_CAP_FILE_WR;
constexpr int Fb = CEPH_CAP_FILE_BUFFER;
constexpr int CAPS_AUTH = As | Ax;
constexpr int CAPS_READ = Fs | Fr | Fc;
constexpr int CAPS_FILE = CAPS_READ | Fx | Fw | Fb;
constexpr int CAPS_WRITE = Fx | Fw | Fb;
constexpr int CAPS_ALL = CEPH_CAP_PIN | CAPS_AUTH | CAPS_FILE;

struct Params {
  bool enabled = true;
  bool extended = true;
  // switch the options at random times
  bool toggle = false;
  // The client answers a revoke for a cap it has dropped already with
  // another release (Linux 6.x); otherwise it only sends what is pending.
  bool release_on_revoke = true;
  int num_clients = 3;
  int num_inodes = 3;
  int steps = 500;
  // Inodes freeze and unfreeze.  The MDS defers messages about a frozen
  // inode and handles them later, before the next message.
  bool freeze = true;
  // what goes wrong on purpose, to test this test
  enum Fault {
    NONE,
    // a message that was handled early is handled again when its turn comes
    HANDLE_TWICE,
    // a release that was handled early is handled again with its request
    HANDLE_REQUEST_RELEASE_TWICE,
    // early messages are handled in the opposite order
    REVERSE_EARLY,
    // messages that were handled early trim the completed flushes
    TRIM_EARLY,
  } fault = NONE;
};

struct Totals {
  uint64_t messages = 0;
  uint64_t expedited = 0;
  uint64_t early_updates = 0;
  uint64_t early_releases = 0;
  uint64_t early_request_releases = 0;
  uint64_t revokes = 0;
  uint64_t flushes = 0;
};

class Model {
public:
  Model(const Params &p, uint64_t seed)
    : p(p), rng(seed), expediter(g_ceph_context) {
    expediter.set_enabled(p.enabled);
    expediter.set_extended(p.extended);
    for (int c = 0; c < p.num_clients; c++) {
      clients.emplace_back();
      clients.back().con = ceph::make_ref<FakeConnection>();
      clients.back().session = ceph::make_ref<Session>(nullptr);
      clients.back().inodes.resize(p.num_inodes);
    }
    inodes.resize(p.num_inodes);
    truth.resize(p.num_inodes);
    // Each run has its own mix, which finds more than one mix for all: how
    // fast the MDS and the network are, and what the clients do.
    mds_speed = 1 + rnd(20);
    receive_speed = 1 + rnd(20);
    answer_speed = 1 + rnd(20);
    client_speed = 1 + rnd(20);
    for (auto &w : weights)
      total_weight += w = rnd(3) ? 1 + rnd(8) : 0;
    ++weights[0];
    ++total_weight;
  }

  ~Model() {
    for (auto &in : inodes) {
      for (auto &[c, cap] : in.caps)
	unlink(*cap);
    }
  }

  // Returns an empty string, or what went wrong.
  std::string run(Totals *totals) {
    for (int i = 0; i < p.steps && error.empty(); i++)
      step(false);
    // let everything settle: no new work, all messages handled
    mds_speed = receive_speed = answer_speed = 20;
    client_speed = 1;
    for (auto &c : clients)
      client_settle(c);
    for (int i = 0; i < 20000 && error.empty() && !settled(); i++)
      step(true);
    if (error.empty())
      check_final();
    if (totals) {
      totals->messages += num_messages;
      totals->expedited += expediter.get_num_expedited();
      totals->early_updates += num_early[CapAckExpediter::EarlyItem::UPDATE];
      totals->early_releases += num_early[CapAckExpediter::EarlyItem::RELEASE];
      totals->early_request_releases +=
	num_early[CapAckExpediter::EarlyItem::REQUEST_RELEASE];
      totals->revokes += num_revokes;
      totals->flushes += num_flushes;
    }
    return error;
  }

private:
  // ---- client side ----

  struct Flush {
    uint64_t tid;
    int bits;
  };
  struct ClientInode {
    // the cap; cap_id 0: none
    uint64_t cap_id = 0;
    int issued = 0;
    int implemented = 0;
    ceph_seq_t seq = 0;
    ceph_seq_t issue_seq = 0;
    int mds_wanted = 0;
    // an operation uses these caps right now
    int used = 0;
    bool open_rd = false;
    bool open_wr = false;
    int dirty = 0;
    std::list<Flush> flushing;
    uint64_t file_val = 0;
    uint64_t auth_val = 0;
    int requests = 0;  // on their way; they hold the inode

    int wanted() const {
      return (open_rd ? CAPS_READ : 0) | (open_wr ? CAPS_FILE : 0);
    }
    int dirty_or_flushing() const {
      int d = dirty;
      for (const auto &f : flushing)
	d |= f.bits;
      return d;
    }
  };
  struct Client {
    ConnectionRef con;
    ceph::ref_t<Session> session;
    std::vector<ClientInode> inodes;
    std::vector<ceph_mds_cap_item> releases;
    uint64_t last_tid = 0;
    std::deque<ceph::ref_t<Message>> to_mds;
    struct FromMds {
      enum { CAPS, FLUSH_ACK, REPLY } type;
      int ino;
      int op;
      uint64_t cap_id;
      int caps;
      int wanted;
      ceph_seq_t seq;
      uint64_t tid;
      uint64_t file_val, auth_val;
    };
    std::deque<FromMds> from_mds;
    // MDS: queued at the messenger, by priority
    std::deque<ceph::ref_t<Message>> high, normal;
    std::set<uint64_t> completed_flushes;
  };

  // ---- MDS side ----

  enum LockState { SYNC, EXCL, MIX, LOCK };
  struct ModelLock {
    LockState state = SYNC;
    LockState target = SYNC;
    int loner = -1;
    int target_loner = -1;
    bool stable() const { return state == target && loner == target_loner; }
  };
  struct Op {
    int client;
    enum { GETATTR_FILE, GETATTR_AUTH, OPEN_RD, OPEN_WR, SET_FILE, SET_AUTH }
      type;
    bool needs(bool file) const {
      switch (type) {
      case GETATTR_FILE:
      case SET_FILE:
	return file;
      case GETATTR_AUTH:
      case SET_AUTH:
	return !file;
      default:
	return true;
      }
    }
  };
  struct Inode {
    ModelLock file, auth;
    uint64_t file_val = 0;
    uint64_t auth_val = 0;
    std::map<int, std::unique_ptr<Capability>> caps;
    std::deque<Op> ops;
    bool frozen = false;
    std::deque<std::function<void()>> wait_unfreeze;

    Inode() = default;
    Inode(Inode&&) = default;
    Inode(const Inode&) = delete;
  };

  static inodeno_t ino_of(int i) { return inodeno_t(0x1000 + i); }
  static int index_of(uint64_t ino) { return int(ino - 0x1000); }
  int rnd(int n) { return int(rng() % n); }
  void fail(const std::string &s) {
    if (error.empty())
      error = "step " + std::to_string(steps_done) + ": " + s;
  }
  static std::string str(int caps) { return ccap_string(caps); }
  // CAP_ACK_ORDER_TRACE prints what happens
  template<typename... T>
  void trace(const T&... args) const {
    if (tracing) {
      std::cout << steps_done << ": ";
      (std::cout << ... << args) << std::endl;
    }
  }

  void send(Client &c, ceph::ref_t<Message> m) {
    m->set_src(entity_name_t::CLIENT(100 + (&c - &clients[0])));
    m->set_connection(c.con);
    m->set_priority(CEPH_MSG_PRIO_DEFAULT);
    trace("client ", name(c), " sends ", *m);
    c.to_mds.push_back(std::move(m));
    ++num_messages;
  }

  // __ceph_mark_dirty_caps() and what follows a write to the inode
  void write_locally(Client &c, int i, bool file) {
    auto &in = c.inodes[i];
    // nobody else may have this cached, or change it at the same time
    for (auto &o : clients) {
      auto &oin = o.inodes[i];
      if (&o == &c || !oin.cap_id)
	continue;
      const int conflict = file ?
	(in.issued & Fx ? CAPS_FILE : Fs | Fx | Fc | Fb) : CAPS_AUTH;
      if (oin.implemented & conflict)
	fail("client " + name(c) + " changes inode " + std::to_string(i) +
	     " while client " + name(o) + " has " + str(oin.implemented));
    }
    if (file) {
      in.file_val = ++truth[i].file;
      truth[i].file_by = index(c);
      in.dirty |= (in.issued & Fx) ? Fx : Fw;
    } else {
      in.auth_val = ++truth[i].auth;
      truth[i].auth_by = index(c);
      in.dirty |= Ax;
    }
    trace("client ", name(c), " changes inode ", i, " file ", in.file_val,
	  " auth ", in.auth_val, " with ", str(in.issued));
  }
  int index(const Client &c) const { return int(&c - &clients[0]); }
  std::string name(const Client &c) const { return std::to_string(index(c)); }

  // what the client may read without asking the MDS has to be current
  void check_cached(Client &c, int i) {
    auto &in = c.inodes[i];
    if (!in.cap_id)
      return;
    if ((in.issued & (Fs | Fx)) && in.file_val != truth[i].file)
      fail("client " + name(c) + " with " + str(in.issued) + " sees file " +
	   std::to_string(in.file_val) + " of inode " + std::to_string(i) +
	   ", not " + std::to_string(truth[i].file));
    if ((in.issued & (As | Ax)) && in.auth_val != truth[i].auth)
      fail("client " + name(c) + " with " + str(in.issued) + " sees auth " +
	   std::to_string(in.auth_val) + " of inode " + std::to_string(i) +
	   ", not " + std::to_string(truth[i].auth));
  }

  // __prep_cap() and __send_cap()
  void send_update(Client &c, int i, bool flush, int retain) {
    auto &in = c.inodes[i];
    int flushing = 0;
    uint64_t tid = 0;
    if (flush && in.dirty) {
      flushing = in.dirty;
      in.dirty = 0;
      tid = ++c.last_tid;
      in.flushing.push_back({tid, flushing});
      ++num_flushes;
    }
    in.issued &= retain;
    in.implemented &= in.issued | in.used;
    in.mds_wanted = in.wanted();
    auto m = ceph::make_message<MClientCaps>(
      CEPH_CAP_OP_UPDATE, ino_of(i), inodeno_t(1), in.cap_id, in.seq,
      in.implemented, in.wanted(), flushing, 0, 0);
    m->head.issue_seq = in.issue_seq;
    m->set_client_tid(tid);
    m->set_oldest_flush_tid(oldest_flush_tid(c));
    m->set_size(in.file_val);
    m->change_attr = in.auth_val;
    // the last one of a sync(), or after a writeback
    if (flushing && rnd(4) == 0)
      m->flags = MClientCaps::FLAG_SYNC;
    send(c, m);
  }
  static uint64_t oldest_flush_tid(const Client &c) {
    uint64_t oldest = c.last_tid + 1;
    for (const auto &in : c.inodes) {
      for (const auto &f : in.flushing)
	oldest = std::min(oldest, f.tid);
    }
    return oldest;
  }

  // ceph_check_caps()
  void check_caps(Client &c, int i, bool force = false) {
    auto &in = c.inodes[i];
    if (!in.cap_id)
      return;
    const int want = in.wanted();
    int retain = want | in.used | CEPH_CAP_PIN;
    retain |= want ? CAPS_ALL : As | CAPS_READ;
    const int revoking = in.implemented & ~in.issued;
    if (force || in.dirty ||
	(revoking && !(revoking & in.used)) ||
	(want & ~in.mds_wanted) ||
	(in.issued & ~retain))
      send_update(c, i, true, retain);
  }

  // ceph_encode_inode_release()
  void encode_release(Client &c, int i, int drop, MClientRequest &req) {
    auto &in = c.inodes[i];
    drop &= ~(in.used | in.dirty_or_flushing());
    if (!in.cap_id || !(in.issued & drop))
      return;
    in.issued &= ~drop;
    in.implemented &= ~drop;
    in.mds_wanted = in.wanted();
    ceph_mds_request_release r{};
    r.ino = ino_of(i).val;
    r.cap_id = in.cap_id;
    r.caps = in.implemented;
    r.wanted = in.mds_wanted;
    r.seq = in.seq;
    r.issue_seq = in.issue_seq;
    req.releases.push_back(MClientRequest::Release(r, ""));
  }

  void send_request(Client &c, int i, int op, int flags = 0) {
    auto req = ceph::make_message<MClientRequest>(op);
    req->set_filepath(filepath("", ino_of(i)));
    if (op == CEPH_MDS_OP_GETATTR)
      req->head.args.getattr.mask = rnd(2) ? As : Fs;
    if (op == CEPH_MDS_OP_OPEN)
      req->head.args.open.flags = flags;
    if (op == CEPH_MDS_OP_SETATTR) {
      const bool file = rnd(2);
      req->head.args.setattr.mask = file ? CEPH_SETATTR_MTIME :
	CEPH_SETATTR_MODE;
      if (rnd(3))
	encode_release(c, i, file ? CAPS_FILE : CAPS_AUTH, *req);
    }
    if (rnd(4) == 0) {
      // like the target or the parent of an unlink or rename
      encode_release(c, rnd(p.num_inodes), rnd(2) ? CAPS_FILE : CAPS_AUTH,
		     *req);
    }
    ++c.inodes[i].requests;
    send(c, req);
  }

  void drop_inode(Client &c, int i) {
    auto &in = c.inodes[i];
    if (!in.cap_id || in.used || in.wanted() || in.dirty ||
	!in.flushing.empty() || in.requests)
      return;
    queue_release(c, i, in.cap_id, in.issue_seq);
    in = ClientInode();
  }
  void queue_release(Client &c, int i, uint64_t cap_id, ceph_seq_t seq) {
    ceph_mds_cap_item item{};
    item.ino = ino_of(i).val;
    item.cap_id = cap_id;
    item.seq = seq;
    c.releases.push_back(item);
  }
  void send_releases(Client &c) {
    if (c.releases.empty())
      return;
    auto m = ceph::make_message<MClientCapRelease>();
    m->caps = c.releases;
    c.releases.clear();
    send(c, m);
  }

  void client_act(Client &c) {
    const int i = rnd(p.num_inodes);
    auto &in = c.inodes[i];
    int what = rnd(total_weight);
    int action = 0;
    while (what >= weights[action])
      what -= weights[action++];
    switch (action) {
    case 0:
      in.open_wr = !in.open_wr;
      opened(c, i, O_RDWR);
      break;
    case 1:
      in.open_rd = !in.open_rd;
      opened(c, i, O_RDONLY);
      break;
    case 2:
      if (in.cap_id && in.open_wr && (in.issued & Fw))
	write_locally(c, i, true);
      break;
    case 3:
      if (in.cap_id && (in.issued & Ax))
	write_locally(c, i, false);
      break;
    case 4:
      // an operation starts
      if (!in.used && in.cap_id)
	in.used = in.issued & CAPS_FILE & int(rng());
      break;
    case 5:
      // it ends, and lets the caps go
      if (in.used) {
	in.used = 0;
	check_caps(c, i);
      }
      break;
    case 6:
      // the delayed check, or a flush of its own
      check_caps(c, i, rnd(4) == 0);
      break;
    case 7:
      drop_inode(c, i);
      break;
    case 8:
      send_releases(c);
      break;
    case 9:
      send_request(c, i, CEPH_MDS_OP_GETATTR);
      break;
    case 10:
      send_request(c, i, CEPH_MDS_OP_SETATTR);
      break;
    case 11:
      // The client sends its pending flushes again, as after a cap import.
      for (const auto &f : in.flushing) {
	in.mds_wanted = in.wanted();
	auto m = ceph::make_message<MClientCaps>(
	  CEPH_CAP_OP_FLUSH, ino_of(i), inodeno_t(1), in.cap_id, in.seq,
	  in.issued | in.implemented, in.wanted(), f.bits, 0, 0);
	m->head.issue_seq = in.issue_seq;
	m->set_client_tid(f.tid);
	m->set_oldest_flush_tid(oldest_flush_tid(c));
	m->set_size(in.file_val);
	m->change_attr = in.auth_val;
	send(c, m);
      }
      break;
    }
  }

  // ceph_open(), or the last close
  void opened(Client &c, int i, int flags) {
    auto &in = c.inodes[i];
    if (in.cap_id) {
      if (rnd(2))
	check_caps(c, i);
    } else if (in.wanted()) {
      send_request(c, i, CEPH_MDS_OP_OPEN, flags);
    }
  }

  void client_receive(Client &c) {
    if (c.from_mds.empty())
      return;
    const auto m = c.from_mds.front();
    c.from_mds.pop_front();
    trace("client ", name(c), " gets type ", int(m.type), " inode ", m.ino,
	  " cap ", m.cap_id, " ", str(m.caps), " seq ", m.seq, " file ",
	  m.file_val, " auth ", m.auth_val);
    auto &in = c.inodes[m.ino];
    switch (m.type) {
    case Client::FromMds::FLUSH_ACK:
      in.flushing.remove_if([&](const Flush &f) { return f.tid == m.tid; });
      break;
    case Client::FromMds::REPLY:
      --in.requests;
      if (!m.cap_id)
	break;
      // ceph_add_cap()
      if (in.cap_id != m.cap_id) {
	if (in.cap_id)
	  fail("a new cap while the client has one");
	in.cap_id = m.cap_id;
	in.issued = in.implemented = in.mds_wanted = 0;
      }
      learn(in, m);
      in.issued = m.caps;
      in.implemented |= m.caps;
      in.mds_wanted |= m.wanted;
      in.seq = in.issue_seq = m.seq;
      if (rnd(2))
	check_caps(c, m.ino);
      break;
    case Client::FromMds::CAPS:
      // handle_cap_grant()
      if (in.cap_id != m.cap_id) {
	if (p.release_on_revoke)
	  queue_release(c, m.ino, m.cap_id, m.seq);
	send_releases(c);
	break;
      }
      {
	learn(in, m);
	const int revoked = in.issued & ~m.caps & CAPS_FILE;
	in.seq = m.seq;
	in.issued = m.caps;
	in.implemented |= m.caps;
	if (m.op != CEPH_CAP_OP_REVOKE) {
	  if (in.open_wr && (in.issued & Fw) && rnd(2))
	    write_locally(c, m.ino, true);
	  check_caps(c, m.ino);
	} else if (!in.used && revoked && rnd(4) == 0) {
	  // Data has to be written back, or cached pages to be invalidated
	  // first.  The answer follows when that is done.
	  in.used = revoked;
	} else {
	  // A revoke is always answered, also if caps are still in use.
	  in.mds_wanted = 0;
	  check_caps(c, m.ino, true);
	}
      }
      break;
    }
    check_cached(c, m.ino);
  }
  // The metadata in a message, unless the client has newer one: with Fx or
  // Ax only the client changes it, with Fw alone others can, too.
  static void learn(ClientInode &in, const Client::FromMds &m) {
    const int caps = in.implemented | in.dirty_or_flushing();
    if (!(caps & (Fx | Fw)))
      in.file_val = m.file_val;
    else if (!(caps & Fx))
      in.file_val = std::max(in.file_val, m.file_val);
    if (!(caps & Ax))
      in.auth_val = m.auth_val;
  }

  // ---- MDS ----

  static int allowed_by(LockState s, bool loner, bool file) {
    switch (s) {
    case SYNC:
      return file ? CAPS_READ : As;
    case EXCL:
      return loner ? (file ? CAPS_FILE : CAPS_AUTH) : 0;
    case MIX:
      return Fr | Fw;
    case LOCK:
      return 0;
    }
    return 0;
  }
  int allowed(const Inode &in, int client) const {
    int a = CEPH_CAP_PIN;
    a |= allowed_by(in.file.state, in.file.loner == client, true) &
      allowed_by(in.file.target, in.file.target_loner == client, true);
    a |= allowed_by(in.auth.state, in.auth.loner == client, false) &
      allowed_by(in.auth.target, in.auth.target_loner == client, false);
    return a;
  }

  Capability *get_cap(int i, int client) {
    auto it = inodes[i].caps.find(client);
    return it == inodes[i].caps.end() ? nullptr : it->second.get();
  }
  static void unlink(Capability &cap) {
    cap.item_revoking_caps.remove_myself();
    cap.item_client_revoking_caps.remove_myself();
    cap.item_session_caps.remove_myself();
  }

  // Locker::issue_caps()
  bool issue_caps(int i) {
    bool issued = false;
    auto &in = inodes[i];
    for (auto &[client, cap] : in.caps) {
      const int may = allowed(in, client);
      const int pending = cap->pending();
      const int wanted = cap->wanted();
      if (!(pending & ~may) && !(wanted & may & ~pending))
	continue;
      // what clients like, too
      if (pending & ~may)
	cap->issue((wanted | CAPS_ALL) & may & pending);
      else
	cap->issue((wanted | CAPS_ALL) & may);
      const bool revoke = pending & ~cap->pending();
      if (revoke) {
	revoking.push_back(&cap->item_revoking_caps);
	expediter.revoke_sent(client_t(100 + client), ino_of(i),
			      cap->get_last_seq());
	++num_revokes;
      }
      clients[client].from_mds.push_back(
	{Client::FromMds::CAPS, i,
	 revoke ? CEPH_CAP_OP_REVOKE : CEPH_CAP_OP_GRANT, cap->get_cap_id(),
	 cap->pending(), wanted, cap->get_last_seq(), 0, in.file_val,
	 in.auth_val});
      issued = true;
    }
    return issued;
  }

  // Every change of the inode at the MDS ends here: finish lock transitions
  // whose caps are back, handle waiting requests, choose the next states.
  void eval(int i) {
    auto &in = inodes[i];
    if (in.frozen)
      return;
    for (int n = 0; n < 1000; n++) {
      bool changed = false;
      for (bool file : {true, false}) {
	auto &l = file ? in.file : in.auth;
	if (l.stable())
	  continue;
	bool gathered = true;
	for (auto &[client, cap] : in.caps) {
	  if (cap->issued() & (file ? CAPS_FILE : CAPS_AUTH) &
	      ~allowed(in, client))
	    gathered = false;
	}
	if (gathered) {
	  l.state = l.target;
	  l.loner = l.target_loner;
	  trace("MDS inode ", i, file ? " file" : " auth", " lock is ",
		int(l.state), " loner ", l.loner, ", file ", in.file_val,
		" auth ", in.auth_val);
	  changed = true;
	  check_values(i, file);
	}
      }
      changed |= handle_ops(i);
      changed |= issue_caps(i);
      if (!changed)
	return;
    }
    fail("the MDS does not settle");
  }

  // Nobody but the loner has write caps any more, so the MDS must have seen
  // the changes of all others.
  void check_values(int i, bool file) {
    auto &in = inodes[i];
    auto &l = file ? in.file : in.auth;
    if (l.state == MIX ||
	(l.state == EXCL &&
	 l.loner == (file ? truth[i].file_by : truth[i].auth_by)))
      return;
    if (file && in.file_val != truth[i].file)
      fail("the MDS has file " + std::to_string(in.file_val) + " of inode " +
	   std::to_string(i) + ", not " + std::to_string(truth[i].file));
    if (!file && in.auth_val != truth[i].auth)
      fail("the MDS has auth " + std::to_string(in.auth_val) + " of inode " +
	   std::to_string(i) + ", not " + std::to_string(truth[i].auth));
  }

  static bool set_target(ModelLock &l, LockState s, int loner = -1) {
    if (l.target == s && l.target_loner == loner)
      return false;
    l.target = s;
    l.target_loner = loner;
    return true;
  }

  static bool is_ready(const ModelLock &l, const Op &op) {
    if (!l.stable())
      return false;
    if (op.type == Op::SET_FILE || op.type == Op::SET_AUTH)
      return l.state == LOCK;
    return l.state == SYNC || (l.state == EXCL && l.loner == op.client);
  }

  // Handle the first request that has the locks it needs.  A lock works for
  // the first request that needs it, or if there is none for what the
  // clients want.
  bool handle_ops(int i) {
    auto &in = inodes[i];
    bool changed = false;
    bool taken[2] = {};
    for (auto it = in.ops.begin(); it != in.ops.end(); ++it) {
      const Op op = *it;
      bool ready = true;
      for (bool file : {true, false}) {
	if (!op.needs(file))
	  continue;
	auto &l = file ? in.file : in.auth;
	if (std::exchange(taken[file], true)) {
	  ready = false;
	} else if (!is_ready(l, op)) {
	  ready = false;
	  if (l.stable())
	    changed |= set_target(l, op.type == Op::SET_FILE ||
				  op.type == Op::SET_AUTH ? LOCK : SYNC);
	}
      }
      if (ready) {
	in.ops.erase(it);
	handle_op(i, op);
	return true;
      }
    }
    for (bool file : {true, false}) {
      if (!taken[file] && (file ? in.file : in.auth).stable())
	changed |= choose_state(i, file);
    }
    return changed;
  }

  void handle_op(int i, const Op &op) {
    auto &in = inodes[i];
    if (op.type == Op::SET_FILE) {
      in.file_val = ++truth[i].file;
      truth[i].file_by = -1;
    } else if (op.type == Op::SET_AUTH) {
      in.auth_val = ++truth[i].auth;
      truth[i].auth_by = -1;
    }
    // the reply, with a cap: CInode::encode_inodestat()
    auto &cap = in.caps[op.client];
    if (!cap)
      cap = std::make_unique<Capability>(
	nullptr, clients[op.client].session.get(), ++last_cap_id);
    if (op.type == Op::OPEN_RD)
      cap->set_wanted(cap->wanted() | CAPS_READ);
    else if (op.type == Op::OPEN_WR)
      cap->set_wanted(cap->wanted() | CAPS_FILE);
    cap->issue_norevoke(allowed(in, op.client));
    cap->set_last_issue();
    clients[op.client].from_mds.push_back(
      {Client::FromMds::REPLY, i, 0, cap->get_cap_id(), cap->pending(),
       cap->wanted(), cap->get_last_seq(), 0, in.file_val, in.auth_val});
  }

  bool choose_state(int i, bool file) {
    auto &in = inodes[i];
    auto &l = file ? in.file : in.auth;
    std::vector<int> writers, readers;
    for (auto &[client, cap] : in.caps) {
      if (cap->wanted() & CAPS_WRITE)
	writers.push_back(client);
      else if (cap->wanted() & CAPS_READ)
	readers.push_back(client);
    }
    if (writers.size() == 1 && readers.empty())
      return set_target(l, EXCL, writers[0]);
    return set_target(l, writers.empty() || !file ? SYNC : MIX);
  }

  // Locker::adjust_cap_wanted()
  static void adjust_wanted(Capability &cap, int wanted, ceph_seq_t issue_seq) {
    if (issue_seq == cap.get_last_issue())
      cap.set_wanted(wanted);
    else if (wanted & ~cap.wanted())
      cap.set_wanted(wanted | cap.wanted());
  }

  // Locker::handle_client_caps()
  //
  // One thing differs.  The MDS recognizes a second copy of a flush by its
  // tid.  If it then defers the message and the tid is trimmed meanwhile, it
  // applies the flush again.  That does not depend on the order of messages.
  // Here it remembers what it recognized (flushed).
  void handle_caps(const ceph::cref_t<MClientCaps> &m, bool flushed = false) {
    const int client = int(m->get_source().num()) - 100;
    const int i = index_of(m->get_ino().val);
    trace("MDS handles caps of client ", client, " for inode ", i, " seq ",
	  m->get_seq(), " ", str(m->get_caps()), " dirty ",
	  str(m->get_dirty()));
    auto &c = clients[client];
    auto &in = inodes[i];
    if (!flushed && c.completed_flushes.count(m->get_client_tid())) {
      ack_flush(client, i, m->get_client_tid());
      flushed = true;
    }
    const int dirty = flushed ? 0 : m->get_dirty();
    if (m->get_oldest_flush_tid() &&
	(!CapAckExpediter::moved_ahead(*m) || p.fault == Params::TRIM_EARLY))
      c.completed_flushes.erase(
	c.completed_flushes.begin(),
	c.completed_flushes.lower_bound(m->get_oldest_flush_tid()));
    if (in.frozen) {
      in.wait_unfreeze.push_back([this, m, flushed] {
	  handle_caps(m, flushed);
      });
      return;
    }
    Capability *cap = get_cap(i, client);
    if (!cap || cap->get_cap_id() != m->get_cap_id()) {
      if (dirty)
	fail("a flush of client " + std::to_string(client) + " for inode " +
	     std::to_string(i) + " finds no cap");
      return;
    }
    cap->confirm_receipt(m->get_seq(), m->get_caps() & cap->issued(),
			 m->get_issue_seq());
    note_revoke_done(i, client);
    adjust_wanted(*cap, m->get_wanted(), m->get_issue_seq());
    if (dirty) {
      apply(i, client, dirty, m->get_size(), m->change_attr);
      c.completed_flushes.insert(m->get_client_tid());
      ack_flush(client, i, m->get_client_tid());
    }
    eval(i);
  }
  // Locker::note_revoke_done()
  void note_revoke_done(int i, int client) {
    Capability *cap = get_cap(i, client);
    if (!cap || !cap->revoking())
      expediter.revoke_done(client_t(100 + client), ino_of(i));
  }
  void ack_flush(int client, int i, uint64_t tid) {
    clients[client].from_mds.push_back(
      {Client::FromMds::FLUSH_ACK, i, 0, 0, 0, 0, 0, tid, 0, 0});
  }
  void apply(int i, int client, int dirty, uint64_t file, uint64_t auth) {
    auto &in = inodes[i];
    // An exclusive cap makes the client's value the only one.  Under Fw
    // alone others can write at the same time, and the latest one wins.
    if (dirty & (Fx | Fw)) {
      if ((dirty & Fx) && file < in.file_val)
	fail("client " + std::to_string(client) + " flushes file " +
	     std::to_string(file) + " of inode " + std::to_string(i) +
	     " after " + std::to_string(in.file_val));
      in.file_val = std::max(in.file_val, file);
    }
    if (dirty & Ax) {
      if (auth < in.auth_val)
	fail("client " + std::to_string(client) + " flushes auth " +
	     std::to_string(auth) + " of inode " + std::to_string(i) +
	     " after " + std::to_string(in.auth_val));
      in.auth_val = std::max(in.auth_val, auth);
    }
  }

  // Locker::_do_cap_release()
  void handle_release(int client, const ceph_mds_cap_item &item) {
    const int i = index_of(item.ino);
    trace("MDS handles release of client ", client, " for inode ", i, " cap ",
	  item.cap_id, " seq ", item.seq);
    auto &in = inodes[i];
    Capability *cap = get_cap(i, client);
    if (!cap || cap->get_cap_id() != item.cap_id)
      return;
    if (in.frozen) {
      in.wait_unfreeze.push_back([this, client, item] {
	  handle_release(client, item);
      });
      return;
    }
    if (item.seq < cap->get_last_issue()) {
      cap->clean_revoke_from(item.seq);
      note_revoke_done(i, client);
      eval(i);
      return;
    }
    unlink(*cap);
    in.caps.erase(client);
    note_revoke_done(i, client);
    eval(i);
  }

  // Locker::process_request_cap_release()
  void handle_embedded(int client, const ceph_mds_request_release &item) {
    const int i = index_of(item.ino);
    trace("MDS handles embedded release of client ", client, " for inode ", i,
	  " seq ", item.seq, " ", str(item.caps));
    auto &in = inodes[i];
    Capability *cap = get_cap(i, client);
    if (!cap || cap->get_cap_id() != item.cap_id)
      return;
    if (in.frozen) {
      in.wait_unfreeze.push_back([this, client, item] {
	  handle_embedded(client, item);
      });
      return;
    }
    cap->confirm_receipt(item.seq, int(item.caps) & cap->issued(),
			 item.issue_seq);
    note_revoke_done(i, client);
    adjust_wanted(*cap, item.wanted, item.issue_seq);
    eval(i);
  }

  void handle_request(const ceph::cref_t<MClientRequest> &m) {
    const int client = int(m->get_source().num()) - 100;
    const int i = index_of(m->get_filepath().get_ino().val);
    unsigned n = 0;
    for (const auto &r : m->releases) {
      if (!m->is_release_handled(n++) ||
	  p.fault == Params::HANDLE_REQUEST_RELEASE_TWICE)
	handle_embedded(client, r.item);
    }
    Op op{client, m->head.args.getattr.mask & CEPH_CAP_AUTH_SHARED ?
	  Op::GETATTR_AUTH : Op::GETATTR_FILE};
    if (m->get_op() == CEPH_MDS_OP_OPEN)
      op.type = (m->head.args.open.flags & O_RDWR) ? Op::OPEN_WR : Op::OPEN_RD;
    else if (m->get_op() == CEPH_MDS_OP_SETATTR)
      op.type = (m->head.args.setattr.mask & CEPH_SETATTR_MTIME) ?
	Op::SET_FILE : Op::SET_AUTH;
    inodes[i].ops.push_back(op);
    eval(i);
  }

  void handle(const ceph::cref_t<Message> &m) {
    switch (m->get_type()) {
    case CEPH_MSG_CLIENT_CAPS:
      handle_caps(ceph::ref_cast<MClientCaps>(m));
      break;
    case CEPH_MSG_CLIENT_CAPRELEASE:
      for (const auto &item :
	     static_cast<const MClientCapRelease&>(*m).caps)
	handle_release(int(m->get_source().num()) - 100, item);
      break;
    case CEPH_MSG_CLIENT_REQUEST:
      handle_request(ceph::ref_cast<MClientRequest>(m));
      break;
    }
    // MDSRank::_advance_queues()
    run_finished();
  }
  void run_finished() {
    while (!finished.empty()) {
      auto f = std::move(finished.front());
      finished.pop_front();
      f();
    }
  }

  // the messenger thread: receive one message
  void mds_receive(Client &c) {
    if (c.to_mds.empty())
      return;
    auto m = c.to_mds.front();
    c.to_mds.pop_front();
    expediter.preprocess(m);
    (m->get_priority() > CEPH_MSG_PRIO_DEFAULT ?
     c.high : c.normal).push_back(m);
  }

  // MDSDaemon::ms_dispatch2() for one message
  void mds_dispatch() {
    std::vector<std::deque<ceph::ref_t<Message>>*> queues;
    for (auto &c : clients) {
      if (!c.high.empty())
	queues.push_back(&c.high);
    }
    if (queues.empty()) {
      for (auto &c : clients) {
	if (!c.normal.empty())
	  queues.push_back(&c.normal);
      }
    }
    if (queues.empty())
      return;
    auto &q = *queues[rnd(queues.size())];
    auto m = q.front();
    q.pop_front();
    // If another thread has unfrozen an inode, the MDS makes sure that what was
    // deferred comes first only while the extended rules apply (see
    // MDSRankDispatcher::finish_deferred_caps()).  That is not what this test is
    // about.
    run_finished();

    const bool extended = expediter.may_be_extended();
    bool handled = false;
    if (!extended)
      handled = expediter.dispatched(m);
    if (extended) {
      handle_early();
      handled = expediter.dispatched(m);
    }
    if (!handled || p.fault == Params::HANDLE_TWICE)
      handle(m);
  }

  // MDSDaemon::handle_early_cap_messages()
  void handle_early() {
    std::vector<CapAckExpediter::EarlyItem> items;
    CapAckExpediter::EarlyItem item;
    while (expediter.next_early(item)) {
      if (p.fault == Params::REVERSE_EARLY)
	items.insert(items.begin(), item);
      else
	handle_early(item);
    }
    for (const auto &i : items)
      handle_early(i);
  }
  void handle_early(const CapAckExpediter::EarlyItem &item) {
    const int client = int(item.client.v) - 100;
    trace("MDS handles ", *item.m, " of client ", client, " early, kind ",
	  int(item.kind), " index ", item.index);
    ++num_early[item.kind];
    switch (item.kind) {
    case CapAckExpediter::EarlyItem::UPDATE:
      handle(item.m);
      break;
    case CapAckExpediter::EarlyItem::RELEASE:
      handle_release(client, static_cast<const MClientCapRelease&>(*item.m).
		     caps[item.index]);
      break;
    case CapAckExpediter::EarlyItem::REQUEST_RELEASE:
      handle_embedded(client, static_cast<const MClientRequest&>(*item.m).
		      releases[item.index].item);
      break;
    }
    run_finished();
  }

  // Locker::caps_tick()
  void mds_tick() {
    std::vector<std::pair<client_t, inodeno_t>> still;
    for (int i = 0; i < p.num_inodes; i++) {
      for (auto &[client, cap] : inodes[i].caps) {
	if (cap->item_revoking_caps.is_on_list())
	  still.emplace_back(client_t(100 + client), ino_of(i));
      }
    }
    expediter.retain_revokes(still);
    expediter.trim_connections();
  }

  // the inode is part of a subtree that is about to move, or not any more
  void toggle_freeze(int i) {
    auto &in = inodes[i];
    in.frozen = !in.frozen;
    if (in.frozen)
      return;
    // The waiters run after the next message, or when the progress thread
    // gets to it.
    while (!in.wait_unfreeze.empty()) {
      finished.push_back(std::move(in.wait_unfreeze.front()));
      in.wait_unfreeze.pop_front();
    }
    finished.push_back([this, i] { eval(i); });
  }

  void step(bool drain) {
    ++steps_done;
    auto &c = clients[rnd(clients.size())];
    if (rnd(100) < 94) {
      int what = rnd(mds_speed + receive_speed + answer_speed + client_speed);
      if ((what -= mds_speed) < 0)
	mds_dispatch();
      else if ((what -= receive_speed) < 0)
	mds_receive(c);
      else if ((what -= answer_speed) < 0)
	client_receive(c);
      else if (!drain)
	client_act(c);
      else
	client_settle(c);
      check_issued();
      return;
    }
    switch (rnd(6)) {
    case 0:
    case 1:
      mds_tick();
      break;
    case 2:
    case 3: {
      const int i = rnd(p.num_inodes);
      if (inodes[i].frozen || (p.freeze && !drain))
	toggle_freeze(i);
      break;
    }
    case 4:
      run_finished();
      break;
    case 5:
      if (p.toggle) {
	expediter.set_enabled(rnd(4));
	expediter.set_extended(rnd(2));
      }
      break;
    }
    check_issued();
  }

  // no new work, only what is left
  void client_settle(Client &c) {
    send_releases(c);
    for (int i = 0; i < p.num_inodes; i++) {
      c.inodes[i].used = 0;
      check_caps(c, i);
    }
  }

  // The MDS must know of everything that a client holds.
  void check_issued() {
    for (int c = 0; c < p.num_clients; c++) {
      for (int i = 0; i < p.num_inodes; i++) {
	const auto &in = clients[c].inodes[i];
	if (!in.cap_id)
	  continue;
	const Capability *cap = get_cap(i, c);
	const int known = cap && cap->get_cap_id() == in.cap_id ?
	  cap->issued() : 0;
	if (in.implemented & ~known)
	  fail("client " + std::to_string(c) + " holds " +
	       str(in.implemented) + " on inode " + std::to_string(i) +
	       ", the MDS knows of " + str(known));
      }
    }
  }

  bool settled() const {
    if (!finished.empty())
      return false;
    for (const auto &c : clients) {
      if (!c.to_mds.empty() || !c.from_mds.empty() || !c.high.empty() ||
	  !c.normal.empty() || !c.releases.empty())
	return false;
      for (const auto &in : c.inodes) {
	if (in.dirty || !in.flushing.empty() || in.used ||
	    (in.implemented & ~in.issued))
	  return false;
      }
    }
    for (const auto &in : inodes) {
      if (in.frozen)
	return false;
    }
    return true;
  }

  void check_final() {
    if (!settled())
      return fail("does not settle");
    mds_tick();
    if (expediter.get_num_revoking())
      fail("revokes are left on record");
    if (expediter.get_num_queued() || expediter.get_num_connections())
      fail("messages are left counted");
    for (int i = 0; i < p.num_inodes; i++) {
      auto &in = inodes[i];
      if (!in.ops.empty())
	fail("a request for inode " + std::to_string(i) + " waits for ever");
      if (in.file_val != truth[i].file || in.auth_val != truth[i].auth)
	fail("a change of inode " + std::to_string(i) + " was lost");
      for (int c = 0; c < p.num_clients; c++) {
	const auto &cin = clients[c].inodes[i];
	const Capability *cap = get_cap(i, c);
	if (!cap != !cin.cap_id || (cap && cap->get_cap_id() != cin.cap_id)) {
	  fail("client " + std::to_string(c) + " and the MDS disagree about "
	       "having a cap on inode " + std::to_string(i));
	  continue;
	}
	if (cin.requests)
	  fail("client " + std::to_string(c) + " waits for a reply");
	if (!cap)
	  continue;
	if (cap->issued() != cap->pending() || cap->pending() != cin.issued)
	  fail("client " + std::to_string(c) + " has " + str(cin.issued) +
	       " on inode " + std::to_string(i) + ", the MDS thinks " +
	       str(cap->issued()) + ", pending " + str(cap->pending()));
	// The MDS may think that the client wants more, never less.
	if (cin.wanted() & ~cap->wanted())
	  fail("client " + std::to_string(c) + " wants " + str(cin.wanted()) +
	       " on inode " + std::to_string(i) + ", the MDS thinks " +
	       str(cap->wanted()));
      }
    }
  }

  const Params p;
  const bool tracing = getenv("CAP_ACK_ORDER_TRACE") != nullptr;
  std::mt19937_64 rng;
  CapAckExpediter expediter;
  std::vector<Client> clients;
  std::vector<Inode> inodes;
  // the latest change of each inode, and the client that made it
  struct Truth {
    uint64_t file = 0;
    uint64_t auth = 0;
    int file_by = -1;
    int auth_by = -1;
  };
  std::vector<Truth> truth;
  xlist<Capability*> revoking;
  std::deque<std::function<void()>> finished;
  uint64_t last_cap_id = 0;
  int mds_speed;
  int receive_speed;
  int answer_speed;
  int client_speed;
  std::array<int, 12> weights;
  int total_weight = 0;
  int steps_done = 0;
  std::string error;
  uint64_t num_messages = 0;
  uint64_t num_early[3] = {};
  uint64_t num_revokes = 0;
  uint64_t num_flushes = 0;
};

// CAP_ACK_ORDER_RUNS and CAP_ACK_ORDER_SEED run more, or repeat one run.
void check(const Params &p, Totals *totals = nullptr)
{
  const char *runs_env = getenv("CAP_ACK_ORDER_RUNS");
  const char *seed_env = getenv("CAP_ACK_ORDER_SEED");
  const uint64_t runs = runs_env ? strtoull(runs_env, nullptr, 0) : 5000;
  const uint64_t first = seed_env ? strtoull(seed_env, nullptr, 0) : 1;
  Totals t;
  int failed = 0;
  for (uint64_t seed = first; seed < first + runs && failed < 5; seed++) {
    Model model(p, seed);
    const auto error = model.run(&t);
    EXPECT_EQ("", error) << "seed " << seed;
    failed += !error.empty();
  }
  std::cout << t.messages << " messages, " << t.revokes << " revokes, "
	    << t.flushes << " flushes; ahead: " << t.expedited
	    << " updates (" << t.early_updates << " by the extended rules), "
	    << t.early_releases << " releases, " << t.early_request_releases
	    << " releases of requests" << std::endl;
  if (totals)
    *totals = t;
}

} // namespace

// The model itself: everything is handled in order.
//
// Without the extended rules the MDS can handle a new message before the
// retry of an older one that was deferred.  So nothing freezes in this test and
// in the next one.
TEST(CapAckOrder, Off)
{
  Params p;
  p.enabled = p.extended = p.freeze = false;
  Totals t;
  check(p, &t);
  EXPECT_EQ(0u, t.expedited + t.early_updates + t.early_releases);
}

TEST(CapAckOrder, Basic)
{
  Params p;
  p.extended = p.freeze = false;
  Totals t;
  check(p, &t);
  EXPECT_LT(0u, t.expedited);
  EXPECT_EQ(0u, t.early_updates + t.early_releases);
}

TEST(CapAckOrder, Extended)
{
  Params p;
  Totals t;
  check(p, &t);
  EXPECT_LT(0u, t.expedited);
  EXPECT_LT(0u, t.early_updates);
  EXPECT_LT(0u, t.early_releases);
  EXPECT_LT(0u, t.early_request_releases);
}

TEST(CapAckOrder, ExtendedNoReleaseOnRevoke)
{
  Params p;
  p.release_on_revoke = false;
  check(p);
}

TEST(CapAckOrder, ExtendedOneInode)
{
  Params p;
  p.num_inodes = 1;
  check(p);
}

TEST(CapAckOrder, OptionsSwitchedMeanwhile)
{
  Params p;
  p.toggle = true;
  check(p);
}

// If something goes wrong, the model notices.
class CapAckOrderFault : public ::testing::TestWithParam<Params::Fault> {};

TEST_P(CapAckOrderFault, IsNoticed)
{
  Params p;
  p.fault = GetParam();
  std::string error;
  uint64_t seed = 0;
  while (error.empty() && ++seed < 100000) {
    Model model(p, seed);
    error = model.run(nullptr);
  }
  EXPECT_NE("", error);
  std::cout << "seed " << seed << ": " << error << std::endl;
}

INSTANTIATE_TEST_SUITE_P(Faults, CapAckOrderFault, ::testing::Values(
  Params::HANDLE_TWICE, Params::HANDLE_REQUEST_RELEASE_TWICE,
  Params::REVERSE_EARLY, Params::TRIM_EARLY));
