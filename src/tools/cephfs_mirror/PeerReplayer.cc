// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include <stack>
#include <unordered_set>
#include <fcntl.h>
#include <algorithm>
#include <sys/time.h>
#include <sys/file.h>
#include <boost/scope_exit.hpp>
#include "include/uuid.h"

#include "common/admin_socket.h"
#include "common/ceph_context.h"
#include "common/debug.h"
#include "common/errno.h"
#include "common/perf_counters.h"
#include "common/perf_counters_collection.h"
#include "common/perf_counters_key.h"
#include "common/strtol.h"
#include "include/stringify.h"
#include "FSMirror.h"
#include "PeerReplayer.h"
#include "Utils.h"
#include "ServiceDaemon.h"

#include "json_spirit/json_spirit.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_cephfs_mirror
#undef dout_prefix
#define dout_prefix *_dout << "cephfs::mirror::PeerReplayer("   \
                           << m_peer.uuid << ") " << __func__

using namespace std;

// Performance Counters
enum {
  l_cephfs_mirror_peer_replayer_first = 6000,
  l_cephfs_mirror_peer_replayer_snaps_synced,
  l_cephfs_mirror_peer_replayer_snaps_deleted,
  l_cephfs_mirror_peer_replayer_snaps_renamed,
  l_cephfs_mirror_peer_replayer_snap_sync_failures,
  l_cephfs_mirror_peer_replayer_avg_sync_time,
  l_cephfs_mirror_peer_replayer_sync_bytes,
  l_cephfs_mirror_peer_replayer_last_synced_start,
  l_cephfs_mirror_peer_replayer_last_synced_end,
  l_cephfs_mirror_peer_replayer_last_synced_duration,
  l_cephfs_mirror_peer_replayer_last_synced_bytes,
  l_cephfs_mirror_peer_replayer_last,
};

namespace cephfs {
namespace mirror {

namespace {

const std::string PEER_CONFIG_KEY_PREFIX = "cephfs/mirror/peer";
const std::string SERVICE_DAEMON_PEER_INIT_FAILED_KEY("peer_init_failed");

std::string snapshot_dir_path(CephContext *cct, const std::string &path) {
  return path + "/" + cct->_conf->client_snapdir;
}

std::string snapshot_path(const std::string &snap_dir, const std::string &snap_name) {
  return snap_dir + "/" + snap_name;
}

std::string snapshot_path(CephContext *cct, const std::string &path, const std::string &snap_name) {
  if (path == "/" || path.empty()) {
    return "/" + cct->_conf->client_snapdir + "/" + snap_name;
  }
  return path + "/" + cct->_conf->client_snapdir + "/" + snap_name;
}

std::string entry_path(const std::string &dir, const std::string &name) {
  if (dir == "") {
    return name;
  }
  return dir + "/" + name;
}

std::string abs_path(const std::string &cur_dir, const std::string &rel_path) {
  return cur_dir + "/" + rel_path;
}

std::string abs_path(const std::string &cur_dir, const std::string &rel_path,
                     const std::string &snap_name, CephContext *cct) {
  return (cur_dir + "/" + cct->_conf->client_snapdir + "/" + snap_name + "/" +
          rel_path);
}

std::map<std::string, std::string> decode_snap_metadata(snap_metadata *snap_metadata,
                                                        size_t nr_snap_metadata) {
  std::map<std::string, std::string> metadata;
  for (size_t i = 0; i < nr_snap_metadata; ++i) {
    metadata.emplace(snap_metadata[i].key, snap_metadata[i].value);
  }

  return metadata;
}

// The value of an xattr that is a number.  The MDS can append something to it.
int parse_number(char *buf, int len, uint64_t *value) {
  buf[len] = '\0';
  char *end;
  *value = std::strtoull(buf, &end, 10);
  return end == buf ? -EINVAL : 0;
}

std::string peer_config_key(const std::string &fs_name, const std::string &uuid) {
  return PEER_CONFIG_KEY_PREFIX + "/" + fs_name + "/" + uuid;
}

class PeerAdminSocketCommand {
public:
  virtual ~PeerAdminSocketCommand() {
  }
  virtual int call(Formatter *f) = 0;
};

class StatusCommand : public PeerAdminSocketCommand {
public:
  explicit StatusCommand(PeerReplayer *peer_replayer)
    : peer_replayer(peer_replayer) {
  }

  int call(Formatter *f) override {
    peer_replayer->peer_status(f);
    return 0;
  }

private:
  PeerReplayer *peer_replayer;
};

// helper to open a directory relative to a file descriptor
int opendirat(MountRef mnt, int dirfd, const std::string &relpath, int flags,
              ceph_dir_result **dirp) {
  int r = ceph_openat(mnt, dirfd, relpath.c_str(), flags | O_DIRECTORY, 0);
  if (r < 0) {
    return r;
  }

  int fd = r;
  r = ceph_fdopendir(mnt, fd, dirp);
  if (r < 0) {
    ceph_close(mnt, fd);
  }
  return r;
}

inline InodeSharedPtr create_inode_shared_ptr(MountRef cmount,
                                              InodeRawPtr inode) {
  if (!inode) {
    return InodeSharedPtr();
  }
  return InodeSharedPtr(inode, InodeDeleter{cmount});
}

inline DirUniquePtr create_dirp_unique_ptr(MountRef cmount, DirRawPtr dirp) {
  if (!dirp) {
    return DirUniquePtr();
  }
  return DirUniquePtr(dirp, DirResultDeleter{cmount});
}

inline FhUniquePtr create_fh_unique_ptr(MountRef cmount, FhRawPtr fh) {
  if (!fh) {
    return FhUniquePtr();
  }
  return FhUniquePtr(fh, FhDeleter{cmount});
}

} // anonymous namespace

class PeerReplayerAdminSocketHook : public AdminSocketHook {
public:
  PeerReplayerAdminSocketHook(CephContext *cct, const Filesystem &filesystem,
                              const Peer &peer, PeerReplayer *peer_replayer)
    : admin_socket(cct->get_admin_socket()) {
    int r;
    std::string cmd;

    // mirror peer status format is name@id uuid
    cmd = "fs mirror peer status "
          + stringify(filesystem.fs_name) + "@" + stringify(filesystem.fscid)
          + " "
          + stringify(peer.uuid);
    r = admin_socket->register_command(
      cmd, this, "get peer mirror status");
    if (r == 0) {
      commands[cmd] = new StatusCommand(peer_replayer);
    }
  }

  ~PeerReplayerAdminSocketHook() override {
    admin_socket->unregister_commands(this);
    for (auto &[command, cmdptr] : commands) {
      delete cmdptr;
    }
  }

  int call(std::string_view command, const cmdmap_t& cmdmap,
           const bufferlist&,
           Formatter *f, std::ostream &errss, bufferlist &out) override {
    auto p = commands.at(std::string(command));
    return p->call(f);
  }

private:
  typedef std::map<std::string, PeerAdminSocketCommand*, std::less<>> Commands;

  AdminSocket *admin_socket;
  Commands commands;
};

PeerReplayer::PeerReplayer(
    CephContext *cct, FSMirror *fs_mirror, RadosRef local_cluster,
    const Filesystem &filesystem, const Peer &peer,
    const std::set<std::string, std::less<>> &directories, MountRef mount,
    ServiceDaemon *service_daemon, FileMirrorPool &file_mirror_pool)
    : m_cct(cct), m_fs_mirror(fs_mirror), m_local_cluster(local_cluster),
      m_filesystem(filesystem), m_peer(peer),
      m_directories(directories.begin(), directories.end()),
      m_local_mount(mount), m_service_daemon(service_daemon),
      m_asok_hook(new PeerReplayerAdminSocketHook(cct, filesystem, peer, this)),
      m_lock(ceph::make_mutex("cephfs::mirror::PeerReplayer::" +
                              stringify(peer.uuid))),
      file_mirror_pool(file_mirror_pool) {
  g_conf().add_observer(this);
  // reset sync stats sent via service daemon
  m_service_daemon->add_or_update_peer_attribute(m_filesystem.fscid, m_peer,
                                                 SERVICE_DAEMON_FAILED_DIR_COUNT_KEY, (uint64_t)0);
  m_service_daemon->add_or_update_peer_attribute(m_filesystem.fscid, m_peer,
                                                 SERVICE_DAEMON_RECOVERED_DIR_COUNT_KEY, (uint64_t)0);

  std::string labels = ceph::perf_counters::key_create("cephfs_mirror_peers",
						       {{"source_fscid", stringify(m_filesystem.fscid)},
							{"source_filesystem", m_filesystem.fs_name},
							{"peer_cluster_name", m_peer.remote.cluster_name},
							{"peer_cluster_filesystem", m_peer.remote.fs_name}});
  PerfCountersBuilder plb(m_cct, labels, l_cephfs_mirror_peer_replayer_first,
			  l_cephfs_mirror_peer_replayer_last);
  auto prio = m_cct->_conf.get_val<int64_t>("cephfs_mirror_perf_stats_prio");
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_snaps_synced,
		      "snaps_synced", "Snapshots Synchronized", "sync", prio);
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_snaps_deleted,
		      "snaps_deleted", "Snapshots Deleted", "del", prio);
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_snaps_renamed,
		      "snaps_renamed", "Snapshots Renamed", "ren", prio);
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_snap_sync_failures,
		      "sync_failures", "Snapshot Sync Failures", "fail", prio);
  plb.add_time_avg(l_cephfs_mirror_peer_replayer_avg_sync_time,
		   "avg_sync_time", "Average Sync Time", "asyn", prio);
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_sync_bytes,
		      "sync_bytes", "Sync Bytes", "sbye", prio);
  plb.add_time(l_cephfs_mirror_peer_replayer_last_synced_start,
	       "last_synced_start", "Last Synced Start", "lsst", prio);
  plb.add_time(l_cephfs_mirror_peer_replayer_last_synced_end,
	       "last_synced_end", "Last Synced End", "lsen", prio);
  plb.add_time(l_cephfs_mirror_peer_replayer_last_synced_duration,
	       "last_synced_duration", "Last Synced Duration", "lsdn", prio);
  plb.add_u64_counter(l_cephfs_mirror_peer_replayer_last_synced_bytes,
		      "last_synced_bytes", "Last Synced Bytes", "lsbt", prio);
  m_perf_counters = plb.create_perf_counters();
  m_cct->get_perfcounters_collection()->add(m_perf_counters);
  dir_scanning_thread = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_dir_scanning_thread");
  remote_delete_threads = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_remote_delete_threads");
  thread_pool_queue_size = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_thread_pool_queue_size");
  max_element_in_cache_per_thread = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_max_element_in_cache_per_thread");
  sync_latest_snapshot =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_sync_latest_snapshot");
  remote_diff_base_upon_start = g_ceph_context->_conf.get_val<bool>(
      "cephfs_mirror_remote_diff_base_upon_start");
  start_syncing =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_start_syncing");
  max_concurrent_directory_syncs = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_max_concurrent_directory_syncs");
  use_snapdiff_api =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_use_snapdiff_api");
  lock_directory_before_sync = g_ceph_context->_conf.get_val<bool>(
      "cephfs_mirror_lock_directory_before_sync");
  remote_timeout =
      g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_remote_timeout");
  local_timeout =
      g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_local_timeout");
  max_consecutive_failures_before_remote_sync =
      g_ceph_context->_conf.get_val<uint64_t>(
          "cephfs_mirror_max_consecutive_failures_before_remote_sync");
  skip_error = g_ceph_context->_conf.get_val<bool>("cephfs_mirror_skip_error");
  use_low_level_api =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_use_low_level_api");
  use_at_statx_dont_sync = g_ceph_context->_conf.get_val<bool>(
      "cephfs_mirror_use_at_statx_dont_sync");
  sync_flags =
      (use_at_statx_dont_sync ? AT_STATX_DONT_SYNC : 0) | AT_SYMLINK_NOFOLLOW;
  stat_flush_counter_gap = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_stat_flush_counter_gap");
  turn_off_assert =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_turn_off_assert");
  snap_prefix =
      g_ceph_context->_conf.get_val<std::string>("cephfs_mirror_snap_prefix");
  sync_from_remote =
      g_ceph_context->_conf.get_val<bool>("cephfs_mirror_sync_from_remote");
  enable_local_batching = g_ceph_context->_conf.get_val<bool>(
      "cephfs_mirror_enable_local_batching");
  local_batch_size =
      g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_local_batch_size");
  reset_inode_before_submission = g_ceph_context->_conf.get_val<bool>(
      "cephfs_mirror_reset_inode_before_submission");
}

PeerReplayer::~PeerReplayer() {
  g_conf().remove_observer(this);
  delete m_asok_hook;
  PerfCounters *perf_counters = nullptr;
  std::swap(perf_counters, m_perf_counters);
  if (perf_counters != nullptr) {
    m_cct->get_perfcounters_collection()->remove(perf_counters);
    delete perf_counters;
  }
}

void PeerReplayer::_inc_failed_count(const std::string &dir_root) {
  auto max_failures = g_ceph_context->_conf.get_val<uint64_t>(
  "cephfs_mirror_max_consecutive_failures_per_directory");
  auto &sync_stat = m_snap_sync_stats.at(dir_root);
  sync_stat->update([&] { sync_stat->last_failed = clock::now(); });
  if (++sync_stat->nr_failures >= max_failures && !sync_stat->failed) {
    sync_stat->update([&] { sync_stat->failed = true; });
    ++m_service_daemon_stats.failed_dir_count;
    m_service_daemon->add_or_update_peer_attribute(m_filesystem.fscid, m_peer,
                                                   SERVICE_DAEMON_FAILED_DIR_COUNT_KEY,
                                                   m_service_daemon_stats.failed_dir_count);
  }
}

void PeerReplayer::_reset_failed_count(const std::string &dir_root) {
  auto &sync_stat = m_snap_sync_stats.at(dir_root);
  if (sync_stat->failed) {
    ++m_service_daemon_stats.recovered_dir_count;
    m_service_daemon->add_or_update_peer_attribute(m_filesystem.fscid, m_peer,
                                                   SERVICE_DAEMON_RECOVERED_DIR_COUNT_KEY,
                                                   m_service_daemon_stats.recovered_dir_count);
  }
  sync_stat->nr_failures.store(0);
  sync_stat->update([&] {
    sync_stat->failed = false;
    sync_stat->last_failed = boost::none;
    sync_stat->last_failed_reason = boost::none;
  });
}

bool PeerReplayer::should_backoff(DirRegistry* registry, int *retval) {

  if (is_stopping()) {
    // ceph defines EBLOCKLISTED to ESHUTDOWN (108). so use
    // EINPROGRESS to identify shutdown.
    *retval = -EINPROGRESS;
    return true;
  }
  if ((!skip_error && registry->failed) || registry->canceled) {
    *retval = -ECANCELED;
    return true;
  }

  if (m_fs_mirror->is_blocklisted()) {
    *retval = -EBLOCKLISTED;
    return true;
  }

  *retval = 0;
  return false;
}

void PeerReplayer::handle_conf_change(const ConfigProxy &conf,
                                      const std::set<std::string> &changed) {
  std::scoped_lock locker(m_lock);
  if (changed.count("cephfs_mirror_dir_scanning_thread")) {
    dir_scanning_thread = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_dir_scanning_thread");
    for (auto& [dir, registry]: m_registered) {
      if (registry->sync_pool) {
        registry->sync_pool->update_state(dir_scanning_thread);
      }
    }
  }
  if (changed.count("cephfs_mirror_remote_delete_threads")) {
    remote_delete_threads = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_remote_delete_threads");
    for (auto &[dir, registry] : m_registered) {
      if (registry->sync_pool) {
        registry->sync_pool->update_max_deleters(remote_delete_threads);
      }
    }
  }
  if (changed.count("cephfs_mirror_thread_pool_queue_size")) {
    thread_pool_queue_size = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_thread_pool_queue_size");
    for (auto &[dir, registry] : m_registered) {
      if (registry->sync_pool) {
        registry->sync_pool->update_qlimit(thread_pool_queue_size);
      }
    }
  }
  if (changed.count("cephfs_mirror_max_element_in_cache_per_thread")) {
    max_element_in_cache_per_thread = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_max_element_in_cache_per_thread");
  }
  if (changed.count("cephfs_mirror_sync_latest_snapshot")) {
    sync_latest_snapshot = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_sync_latest_snapshot");
  }
  if (changed.count("cephfs_mirror_remote_diff_base_upon_start")) {
    remote_diff_base_upon_start = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_remote_diff_base_upon_start");
  }
  if (changed.count("cephfs_mirror_start_syncing")) {
    start_syncing =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_start_syncing");
  }
  if (changed.count("cephfs_mirror_max_concurrent_directory_syncs")) {
    int new_val = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_max_concurrent_directory_syncs");
    nr_replayers += (new_val - max_concurrent_directory_syncs);
    max_concurrent_directory_syncs = new_val;
  }
  if (changed.count("cephfs_mirror_use_snapdiff_api")) {
    use_snapdiff_api =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_use_snapdiff_api");
  }
  if (changed.count("cephfs_mirror_lock_directory_before_sync")) {
    lock_directory_before_sync = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_lock_directory_before_sync");
  }
  if (changed.count("cephfs_mirror_remote_timeout")) {
    remote_timeout =
        g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_remote_timeout");
    // 0 is used with the next connection, see mount()
    if (m_remote_mount && remote_timeout > 0) {
      ceph_set_session_timeout(m_remote_mount, remote_timeout);
    }
  }
  if (changed.count("cephfs_mirror_local_timeout")) {
    local_timeout =
        g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_local_timeout");
    if (local_timeout > 0) {
      ceph_set_session_timeout(m_local_mount, local_timeout);
    }
  }
  if (changed.count("cephfs_mirror_max_consecutive_failures_before_remote_sync")) {
    max_consecutive_failures_before_remote_sync = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_max_consecutive_failures_before_remote_sync");
  }

  if (changed.count("cephfs_mirror_skip_error")) {
    skip_error =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_skip_error");
  }
  if (changed.count("cephfs_mirror_use_low_level_api")) {
    use_low_level_api =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_use_low_level_api");
  }
  if (changed.count("cephfs_mirror_use_at_statx_dont_sync")) {
    use_at_statx_dont_sync = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_use_at_statx_dont_sync");
    sync_flags =
        (use_at_statx_dont_sync ? AT_STATX_DONT_SYNC : 0) | AT_SYMLINK_NOFOLLOW;
  }
  if (changed.count("cephfs_mirror_stat_flush_counter_gap")) {
    stat_flush_counter_gap = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_stat_flush_counter_gap");
  }
  if (changed.count("cephfs_mirror_turn_off_assert")) {
    turn_off_assert =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_turn_off_assert");
  }
  if (changed.count("cephfs_mirror_snap_prefix")) {
    snap_prefix =
        g_ceph_context->_conf.get_val<std::string>("cephfs_mirror_snap_prefix");
  }
  if (changed.count("cephfs_mirror_sync_from_remote")) {
    sync_from_remote =
        g_ceph_context->_conf.get_val<bool>("cephfs_mirror_sync_from_remote");
  }
  if (changed.count("cephfs_mirror_enable_local_batching")) {
    enable_local_batching = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_enable_local_batching");
  }
  if (changed.count("cephfs_mirror_local_batch_size")) {
    local_batch_size = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_local_batch_size");
  }
  if (changed.count("cephfs_mirror_reset_inode_before_submission")) {
    reset_inode_before_submission = g_ceph_context->_conf.get_val<bool>(
        "cephfs_mirror_reset_inode_before_submission");
  }

  m_cond.notify_all();
  dout(0)
      << "cephfs_mirror_file_sync_thread="
      << g_ceph_context->_conf.get_val<uint64_t>(
             "cephfs_mirror_file_sync_thread")
      << ", cephfs_mirror_dir_scanning_thread=" << dir_scanning_thread
      << ", cephfs_mirror_remote_delete_threads=" << remote_delete_threads
      << ", cephfs_mirror_remote_diff_base_upon_start="
      << remote_diff_base_upon_start
      << ", cephfs_mirror_sync_latest_snapshot=" << sync_latest_snapshot
      << ", cephfs_mirror_thread_pool_queue_size=" << thread_pool_queue_size
      << ", cephfs_mirror_max_element_in_cache_per_thread="
      << max_element_in_cache_per_thread
      << ", cephfs_mirror_start_syncing=" << start_syncing
      << ", cephfs_mirror_max_concurrent_directory_syncs="
      << max_concurrent_directory_syncs
      << ", cephfs_mirror_use_snapdiff_api=" << use_snapdiff_api
      << ", cephfs_mirror_lock_directory_before_sync="
      << lock_directory_before_sync
      << ", cephfs_mirror_remote_timeout=" << remote_timeout
      << ", cephfs_mirror_local_timeout=" << local_timeout
      << ", mds_session_blocklist_on_timeout="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_timeout")
      << ", mds_session_blocklist_on_evict="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_evict")
      << ", client_reconnect_stale="
      << g_ceph_context->_conf.get_val<bool>("client_reconnect_stale")
      << ", client_tick_interval="
      << g_ceph_context->_conf.get_val<std::chrono::seconds>(
             "client_tick_interval")
      << ", client_cache_size=" << g_ceph_context->_conf->client_cache_size
      << ", cephfs_mirror_max_consecutive_failures_before_remote_sync="
      << max_consecutive_failures_before_remote_sync
      << ", cephfs_mirror_skip_error=" << skip_error
      << ", cephfs_mirror_use_low_level_api=" << use_low_level_api
      << ", cephfs_mirror_use_at_statx_dont_sync=" << use_at_statx_dont_sync
      << ", cephfs_mirror_stat_flush_counter_gap=" << stat_flush_counter_gap
      << ", cephfs_mirror_turn_off_assert=" << turn_off_assert
      << ", cephfs_mirror_snap_prefix=" << snap_prefix
      << ", cephfs_mirror_sync_from_remote=" << sync_from_remote
      << ", cephfs_mirror_enable_local_batching=" << enable_local_batching
      << ", cephfs_mirror_local_batch_size=" << local_batch_size
      << ", cephfs_mirror_reset_inode_before_submission=" << reset_inode_before_submission
      << dendl;
}

const char **PeerReplayer::get_tracked_conf_keys() const {
  static const char *KEYS[] = {
      "cephfs_mirror_dir_scanning_thread",
      "cephfs_mirror_remote_delete_threads",
      "cephfs_mirror_thread_pool_queue_size",
      "cephfs_mirror_max_element_in_cache_per_thread",
      "cephfs_mirror_sync_latest_snapshot",
      "cephfs_mirror_remote_diff_base_upon_start",
      "cephfs_mirror_start_syncing",
      "cephfs_mirror_max_concurrent_directory_syncs",
      "cephfs_mirror_use_snapdiff_api",
      "cephfs_mirror_lock_directory_before_sync",
      "cephfs_mirror_remote_timeout",
      "cephfs_mirror_local_timeout",
      "cephfs_mirror_max_consecutive_failures_before_remote_sync",
      "cephfs_mirror_skip_error",
      "cephfs_mirror_use_low_level_api",
      "cephfs_mirror_use_at_statx_dont_sync",
      "cephfs_mirror_stat_flush_counter_gap",
      "cephfs_mirror_turn_off_assert",
      "cephfs_mirror_snap_prefix",
      "cephfs_mirror_sync_from_remote",
      "cephfs_mirror_enable_local_batching",
      "cephfs_mirror_local_batch_size",
      "cephfs_mirror_reset_inode_before_submission",
      NULL};
  return KEYS;
}

int PeerReplayer::init() {
  dout(0) << ": version--> 58" << dendl;
  dout(20) << ": initial dir list=[" << m_directories << "]" << dendl;
  for (auto &dir_root : m_directories) {
    m_snap_sync_stats.emplace(dir_root, std::make_shared<SnapSyncStat>());
  }
  // m_service_daemon->add_or_update_peer_attribute(m_filesystem.fscid, m_peer,
  //   SERVICE_DAEMON_FAILED_DIR_COUNT_KEY, (uint64_t)0);
  m_service_daemon->update_peer_info(m_filesystem.fscid, m_peer,
                                     m_snap_sync_stats);

  m_local_perms = ceph_mount_perms(m_local_mount);

  InodeRawPtr raw_ptr = nullptr;
  int r = ceph_ll_lookup_root(m_local_mount, &raw_ptr);
  if (r < 0) {
    derr
        << ": error occurred while doing low level lookup on local root inode: "
        << cpp_strerror(r) << dendl;
    return r;
  }
  m_local_root_inode = create_inode_shared_ptr(m_local_mount, raw_ptr);

  std::scoped_lock locker(m_lock);
  nr_replayers = max_concurrent_directory_syncs =
      g_ceph_context->_conf.get_val<uint64_t>(
          "cephfs_mirror_max_concurrent_directory_syncs");
  // It connects to the remote cluster first.  That can take a while, or fail for
  // now, and nobody has to wait for it.
  scanner_thread = std::make_unique<std::thread>(&PeerReplayer::run_scan, this);
  return 0;
}

int PeerReplayer::connect_remote() {
  auto &remote_client = m_peer.remote.client_name;
  auto &remote_cluster = m_peer.remote.cluster_name;
  auto remote_filesystem = Filesystem{0, m_peer.remote.fs_name};

  std::string key = peer_config_key(m_filesystem.fs_name, m_peer.uuid);
  std::string cmd =
    "{"
      "\"prefix\": \"config-key get\", "
      "\"key\": \"" + key + "\""
    "}";

  bufferlist in_bl;
  bufferlist out_bl;

  int r = m_local_cluster->mon_command(cmd, in_bl, &out_bl, nullptr);
  dout(5) << ": mon command r=" << r << dendl;
  if (r < 0 && r != -ENOENT) {
    return r;
  }

  std::string mon_host;
  std::string cephx_key;
  if (!r) {
    json_spirit::mValue root;
    if (!json_spirit::read(out_bl.to_str(), root)) {
      derr << ": invalid config-key JSON" << dendl;
      return -EBADMSG;
    }
    try {
      auto &root_obj = root.get_obj();
      mon_host = root_obj.at("mon_host").get_str();
      cephx_key = root_obj.at("key").get_str();
      dout(0) << ": remote monitor host=" << mon_host << dendl;
    } catch (std::runtime_error&) {
      derr << ": unexpected JSON received" << dendl;
      return -EBADMSG;
    }
  }

  RadosRef cluster;
  r = connect(remote_client, remote_cluster, &cluster, mon_host, cephx_key, {},
              g_ceph_context->_conf.get_val<std::chrono::seconds>(
                  "cephfs_mirror_mount_timeout"));
  if (r < 0) {
    derr << ": error connecting to remote cluster: " << cpp_strerror(r)
         << dendl;
    return r;
  }

  MountRef mnt = nullptr;
  r = mount(cluster, remote_filesystem, false, &mnt, remote_timeout);
  if (r < 0) {
    derr << ": error mounting remote filesystem=" << remote_filesystem << dendl;
    return r;
  }

  InodeRawPtr raw_ptr = nullptr;
  r = ceph_ll_lookup_root(mnt, &raw_ptr);
  if (r < 0) {
    derr << ": error occurred while doing low level lookup on remote root "
            "inode: "
         << cpp_strerror(r) << dendl;
    ceph_unmount(mnt);
    ceph_release(mnt);
    return r;
  }

  std::scoped_lock locker(m_lock);
  m_remote_cluster = cluster;
  m_remote_mount = mnt;
  m_remote_perms = ceph_mount_perms(m_remote_mount);
  m_remote_root_inode = create_inode_shared_ptr(m_remote_mount, raw_ptr);
  return 0;
}

// Only if no directory is registered.
void PeerReplayer::disconnect_remote() {
  std::unique_lock locker(m_lock);
  m_remote_root_inode = nullptr;
  MountRef mnt = m_remote_mount;
  m_remote_mount = nullptr;
  RadosRef cluster = std::move(m_remote_cluster);
  m_remote_cluster.reset();
  locker.unlock();

  if (mnt) {
    ceph_unmount(mnt);
    ceph_release(mnt);
  }
}

// The remote cluster may be down, or out of reach, now or later.  Keep trying.
bool PeerReplayer::wait_for_remote(std::unique_lock<ceph::mutex> &locker) {
  bool failed = false;
  while (!is_stopping()) {
    locker.unlock();
    int r = connect_remote();
    locker.lock();
    if (r == 0) {
      // also if this is a new replayer after one that could not connect
      m_service_daemon->add_or_update_peer_attribute(
          m_filesystem.fscid, m_peer, SERVICE_DAEMON_PEER_INIT_FAILED_KEY,
          false);
      dout(0) << ": connected to the remote file system" << dendl;
      return true;
    }
    if (!failed) {
      failed = true;
      m_service_daemon->add_or_update_peer_attribute(
          m_filesystem.fscid, m_peer, SERVICE_DAEMON_PEER_INIT_FAILED_KEY, true);
    }
    auto interval = g_ceph_context->_conf.get_val<std::chrono::seconds>(
        "cephfs_mirror_restart_mirror_on_failure_interval");
    if (interval.count() == 0) {
      derr << ": no connection to the remote file system, giving up" << dendl;
      return false;
    }
    derr << ": no connection to the remote file system, next try in "
         << interval.count() << " seconds" << dendl;
    m_cond.wait_for(locker, interval, [this] { return is_stopping(); });
  }
  return false;
}

// After a failed sync: has one of our clients been thrown out of its cluster?  It
// will not come back by itself.  The watchers of FSMirror do not notice it, they
// use another client.
bool PeerReplayer::check_mounts(std::unique_lock<ceph::mutex> &locker) {
  m_check_mounts = false;
  locker.unlock();
  bool local = get_mount_status(m_local_mount).blocklisted;
  bool remote = get_mount_status(m_remote_mount).blocklisted;
  if (local) {
    derr << ": local client is blocklisted" << dendl;
    // Mirror starts everything for this file system again
    m_fs_mirror->set_blocklisted_ts();
    locker.lock();
    return false;
  }
  locker.lock();
  if (!remote) {
    return true;
  }
  derr << ": remote client is blocklisted, connecting again" << dendl;
  for (auto &[dir_root, registry] : m_registered) {
    registry->set_failed(-EBLOCKLISTED);
  }
  m_cond.wait(locker, [this] { return is_stopping() || m_registered.empty(); });
  if (is_stopping()) {
    return false;
  }
  locker.unlock();
  disconnect_remote();
  locker.lock();
  return wait_for_remote(locker);
}

void PeerReplayer::shutdown() {
  std::unique_lock locker(m_lock);
  ceph_assert(!m_stopping);
  m_stopping = true;
  // The threads of the pool work for all peers and file systems of this daemon,
  // and also for the next replayer of this peer.  Only drop our own files.
  for (auto &[dir_root, registry] : m_registered) {
    int sync_idx = registry->get_file_sync_queue_idx();
    if (sync_idx >= 0) {
      file_mirror_pool.deactivate_queue(sync_idx);
    }
  }
  m_cond.notify_all();
  dout(20) << dendl;

  locker.unlock();

  // first the one that starts the others
  if (scanner_thread) {
    scanner_thread->join();
    dout(0) << ": scanner threads joined" << dendl;
  }
  {
    std::scoped_lock thread_map_locker(thread_map_lock);
    for (auto &[dir, thread_ptr] : thread_map) {
      thread_ptr->join();
    }
    thread_map.clear();
    dout(0) << ": All threads joined" << dendl;
  }

  m_local_root_inode = nullptr;
  disconnect_remote();
}

void PeerReplayer::add_directory(string_view dir_root) {
  dout(20) << ": dir_root=" << dir_root << dendl;

  std::scoped_lock locker(m_lock);
  // the manager sends all directories again when it has been restarted
  if (std::find(m_directories.begin(), m_directories.end(), dir_root) ==
      m_directories.end()) {
    m_directories.emplace_back(dir_root);
  }
  m_snap_sync_stats.emplace(dir_root, std::make_shared <SnapSyncStat> ());
  m_service_daemon->update_peer_info(m_filesystem.fscid, m_peer,
                                     m_snap_sync_stats);
  m_cond.notify_all();
}

void PeerReplayer::remove_directory(string_view dir_root) {
  dout(20) << ": dir_root=" << dir_root << dendl;
  auto _dir_root = std::string(dir_root);
  std::unique_lock locker(m_lock);
  auto it = std::find(m_directories.begin(), m_directories.end(), _dir_root);
  if (it != m_directories.end()) {
    m_directories.erase(it);
  }

  auto it1 = m_registered.find(_dir_root);
  if (it1 == m_registered.end()) {
    m_snap_sync_stats.erase(_dir_root);
    m_service_daemon->update_peer_info(m_filesystem.fscid, m_peer,
                                        m_snap_sync_stats);
  } else {
    it1->second->canceled.store(true);
    int sync_idx = it1->second->get_file_sync_queue_idx();
    if (sync_idx >= 0) {
      file_mirror_pool.deactivate_queue(sync_idx);
    }
    if (it1->second->sync_pool) {
      it1->second->sync_pool->drain_queue();
    }
  }
  m_deleted_directories.push_back(_dir_root);
  m_cond.notify_all();
}

// The registry must have been released with unlock_directory() before.
void PeerReplayer::unregister_directory(const std::string &dir_root) {
  dout(20) << ": dir_root=" << dir_root << dendl;

  auto it = m_registered.find(dir_root);
  ceph_assert(it != m_registered.end());

  delete it->second;
  it->second = nullptr;
  m_registered.erase(it);
  if (std::find(m_directories.begin(), m_directories.end(), dir_root) == m_directories.end()) {
    m_snap_sync_stats.erase(dir_root);
    m_service_daemon->update_peer_info(m_filesystem.fscid, m_peer,
                                       m_snap_sync_stats);
  }
}

int PeerReplayer::try_lock_directory(const std::string &dir_root,
                                     DirRegistry *registry) {
  dout(20) << ": dir_root=" << dir_root << dendl;

  int r = ceph_open(m_remote_mount, dir_root.c_str(), O_RDONLY | O_DIRECTORY, 0);
  if (r < 0 && r != -ENOENT) {
    derr << ": failed to open remote dir_root=" << dir_root << ": " << cpp_strerror(r)
         << dendl;
    return r;
  }

  if (r == -ENOENT) {
    // we snap under dir_root, so mode does not matter much
    r = ceph_mkdirs(m_remote_mount, dir_root.c_str(), 0755);
    if (r < 0 && r != -EEXIST) {
      derr << ": failed to create remote directory=" << dir_root << ": " << cpp_strerror(r)
           << dendl;
      return r;
    }

    r = ceph_open(m_remote_mount, dir_root.c_str(), O_RDONLY | O_DIRECTORY, 0);
    if (r < 0) {
      derr << ": failed to open remote dir_root=" << dir_root << ": " << cpp_strerror(r)
           << dendl;
      return r;
    }
  }

  registry->fd = r;

  if (lock_directory_before_sync) {
    r = ceph_flock(m_remote_mount, registry->fd, LOCK_EX | LOCK_NB,
                   registry->lock_key);
    if (r != 0) {
      if (r == -EWOULDBLOCK) {
        dout(5) << ": dir_root=" << dir_root << " is locked by cephfs-mirror, "
                << "will retry again" << dendl;
      } else {
        derr << ": failed to lock dir_root=" << dir_root << ": "
             << cpp_strerror(r) << dendl;
      }
      return r;
    }
    registry->locked = true;

    dout(10) << ": dir_root=" << dir_root << " locked" << dendl;
  }

  return 0;
}

void PeerReplayer::unlock_directory(const std::string &dir_root, DirRegistry* registry) {
  dout(20) << ": dir_root=" << dir_root << dendl;
  int r = 0;
  if (registry->locked) {
    r = ceph_flock(m_remote_mount, registry->fd, LOCK_UN, registry->lock_key);
    if (r < 0) {
      derr << ": failed to unlock remote dir_root=" << dir_root << ": "
           << cpp_strerror(r) << dendl;
    }
    registry->locked = false;
  }

  if (registry->fd >= 0) {
    r = ceph_close(m_remote_mount, registry->fd);
    if (r < 0) {
      derr << ": failed to close remote dir_root=" << dir_root << ": " << cpp_strerror(r)
           << dendl;
    }
    registry->fd = -1;
  }

  dout(10) << ": dir_root=" << dir_root << " unlocked" << dendl;
}

int PeerReplayer::build_snap_map(const std::string &dir_root,
                                 std::map<uint64_t, std::string> *snap_map, bool is_remote) {
  auto snap_dir = snapshot_dir_path(m_cct, dir_root);
  dout(20) << ": dir_root=" << dir_root << ", snap_dir=" << snap_dir
           << ", is_remote=" << is_remote << dendl;

  auto lr_str = is_remote ? "remote" : "local";
  auto mnt = is_remote ? m_remote_mount : m_local_mount;

  ceph_dir_result *dirp = nullptr;
  int r = ceph_opendir(mnt, snap_dir.c_str(), &dirp);
  if (r < 0) {
    if (is_remote && r == -ENOENT) {
      return 0;
    }
    derr << ": failed to open " << lr_str << " snap directory=" << snap_dir
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }

  std::map<std::string, uint64_t> snaps;
  struct dirent entry;
  struct ceph_statx stx;
  while ((r = ceph_readdirplus_r(mnt, dirp, &entry, &stx, 0,
                                 AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                                 nullptr)) > 0) {
    auto d_name = std::string(entry.d_name);
    dout(20) << ": entry=" << d_name << dendl;
    if (d_name != "." && d_name != ".." && d_name.rfind("_", 0) != 0) {
      // the device is the id of the snapshot
      snaps.emplace(d_name, stx.stx_dev);
    }
  }
  if (r < 0) {
    // Do not go on with a part of them, or with none: snapshots that are missing
    // in the local list get deleted on the remote side.
    derr << ": failed to read " << lr_str << " snap directory=" << snap_dir
         << ": " << cpp_strerror(r) << dendl;
    ceph_closedir(mnt, dirp);
    return r;
  }

  int rv = 0;
  for (auto &[snap, id] : snaps) {
    if (!is_remote) {
      snap_map->emplace(id, snap);
      continue;
    }
    // the id of the local snapshot is in the metadata of the remote one
    snap_info info;
    auto snap_path = snapshot_path(snap_dir, snap);
    r = ceph_get_snap_info(mnt, snap_path.c_str(), &info);
    if (r < 0) {
      derr << ": failed to fetch " << lr_str << " snap info for snap_path=" << snap_path
           << ": " << cpp_strerror(r) << dendl;
      rv = r;
      break;
    }

    uint64_t snap_id = 0;
    if (!info.nr_snap_metadata) {
      std::string failed_reason = "snapshot '" + snap  + "' has invalid metadata";
      derr << ": " << failed_reason << dendl;
      {
        std::scoped_lock locker(m_lock);
        auto stat_it = m_snap_sync_stats.find(dir_root);
        if (stat_it != m_snap_sync_stats.end()) {
          auto &sync_stat = stat_it->second;
          sync_stat->update(
              [&] { sync_stat->last_failed_reason = failed_reason; });
        }
      }
      rv = -EINVAL;
    } else {
      auto metadata = decode_snap_metadata(info.snap_metadata, info.nr_snap_metadata);
      dout(20) << ": snap_path=" << snap_path << ", metadata=" << metadata << dendl;
      auto it = metadata.find(PRIMARY_SNAP_ID_KEY);
      if (it == metadata.end()) {
        derr << ": snap_path=" << snap_path << " has missing \"" << PRIMARY_SNAP_ID_KEY
             << "\" in metadata" << dendl;
        rv = -EINVAL;
      } else {
        std::string err;
        snap_id = strict_strtoll(it->second, 10, &err);
        if (!err.empty()) {
          derr << ": snap_path=" << snap_path << " has invalid \""
               << PRIMARY_SNAP_ID_KEY << "\": " << it->second << dendl;
          rv = -EINVAL;
        }
      }
    }
    if (info.nr_snap_metadata) {
      ceph_free_snap_info_buffer(&info);
    }

    if (rv != 0) {
      break;
    }
    snap_map->emplace(snap_id, snap);
  }

  r = ceph_closedir(mnt, dirp);
  if (r < 0) {
    derr << ": failed to close " << lr_str << " snap directory=" << snap_dir
         << ": " << cpp_strerror(r) << dendl;
  }

  dout(10) << ": " << lr_str << " snap_map=" << *snap_map << dendl;
  return rv;
}

int PeerReplayer::propagate_snap_deletes(
    const std::string &dir_root, const std::map<uint64_t, std::string> &snaps) {
  dout(5) << ": dir_root=" << dir_root << ", deleted snapshots=" << snaps << dendl;

  for (auto &[_, snap] : snaps) {
    dout(20) << ": deleting dir_root=" << dir_root << ", snapshot=" << snap
             << dendl;
    int r = ceph_rmsnap(m_remote_mount, dir_root.c_str(), snap.c_str());
    if (r < 0) {
      derr << ": failed to delete remote snap dir_root=" << dir_root
           << ", snapshot=" << snaps << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    inc_deleted_snap(dir_root);
    if (m_perf_counters) {
      m_perf_counters->inc(l_cephfs_mirror_peer_replayer_snaps_deleted);
    }
  }

  return 0;
}

int PeerReplayer::propagate_snap_renames(
    const std::string &dir_root,
    const std::map<uint64_t, std::pair<std::string, std::string>> &snaps) {
  dout(10) << ": dir_root=" << dir_root << ", renamed snapshots=" << snaps << dendl;

  auto rename_snap = [&](const std::string &from_name,
                         const std::string &to_name) {
    auto from = snapshot_path(m_cct, dir_root, from_name);
    auto to = snapshot_path(m_cct, dir_root, to_name);
    dout(20) << ": renaming dir_root=" << dir_root << ", snapshot from="
             << from << ", to=" << to << dendl;
    int r = ceph_rename(m_remote_mount, from.c_str(), to.c_str());
    if (r < 0) {
      derr << ": failed to rename remote snap dir_root=" << dir_root
           << ", snapshot from =" << from << ", to=" << to << ": "
           << cpp_strerror(r) << dendl;
    }
    return r;
  };

  auto todo = snaps;
  while (!todo.empty()) {
    // The new name of one snapshot can be the old name of another one.  Take one
    // whose new name is free.
    auto it = std::find_if(todo.begin(), todo.end(), [&todo](auto &snap) {
      return std::none_of(todo.begin(), todo.end(), [&snap](auto &other) {
        return other.second.first == snap.second.second;
      });
    });
    if (it == todo.end()) {
      // They have changed names in a circle.  Move one out of the way.  If we do
      // not get further, the next scan finds it by its id.
      it = todo.begin();
      auto tmp_name = "cephfs-mirror-" + stringify(it->first);
      int r = rename_snap(it->second.first, tmp_name);
      if (r < 0) {
        return r;
      }
      it->second.first = tmp_name;
      continue;
    }
    int r = rename_snap(it->second.first, it->second.second);
    if (r < 0) {
      return r;
    }
    todo.erase(it);
    inc_renamed_snap(dir_root);
    if (m_perf_counters) {
      m_perf_counters->inc(l_cephfs_mirror_peer_replayer_snaps_renamed);
    }
  }

  return 0;
}

// This lists the snapshots.  Once the client has listed them, it keeps their names
// for weeks, and a lookup also finds one that has been deleted since.
//
// The diff base can be gone, then the MDS returns errors.  But its name must not
// belong to a new snapshot: the client names what is in a snapshot by its path, and
// the MDS would compare with the new one.
int PeerReplayer::check_snapshot(const std::string &dir_root,
                                 const Snapshot &snap,
                                 const boost::optional<Snapshot> &diff_base) {
  auto snap_dir = snapshot_dir_path(m_cct, dir_root);
  ceph_dir_result *dirp = nullptr;
  int r = ceph_opendir(m_local_mount, snap_dir.c_str(), &dirp);
  if (r < 0) {
    derr << ": failed to open local snap directory=" << snap_dir << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  struct dirent de;
  struct ceph_statx stx;
  uint64_t snap_id = 0, diff_base_id = 0;
  while ((r = ceph_readdirplus_r(m_local_mount, dirp, &de, &stx, 0,
                                 AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                                 nullptr)) > 0) {
    if (snap.first == de.d_name) {
      snap_id = stx.stx_dev;
    } else if (diff_base && diff_base->first == de.d_name) {
      diff_base_id = stx.stx_dev;
    }
  }
  ceph_closedir(m_local_mount, dirp);
  if (r < 0) {
    derr << ": failed to read local snap directory=" << snap_dir << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (snap_id != snap.second) {
    derr << ": snapshot=" << snap << " of dir_root=" << dir_root
         << " has been deleted" << dendl;
    return -ESTALE;
  }
  if (diff_base_id && diff_base_id != diff_base->second) {
    derr << ": snapshot=" << *diff_base << " of dir_root=" << dir_root
         << " has been replaced by another one" << dendl;
    return -ESTALE;
  }
  return 0;
}

// When a snapshot is deleted, the OSDs drop its data, and reads return zeros
// instead.  So the data that a thread has read is only good if the snapshot has
// been there after that.  One thread looks for all that are waiting.
int PeerReplayer::check_current_snapshot(DirRegistry *registry,
                                         const Snapshot &snap,
                                         ceph::mono_time since) {
  std::scoped_lock lock(registry->snap_check_lock);
  if (registry->snap_seen > since) {
    return 0;
  }
  auto now = ceph::mono_clock::now();

  // This asks the MDS (for something cheap).  With the reply, the client learns
  // about all changes of the snapshots.  Without any, ours is still there.
  uint64_t seq = 0;
  if (registry->live_dir) {
    char buf[32];
    int r = ceph_ll_getxattr(m_local_mount, registry->live_dir.get(),
                             "ceph.dir.pin", buf, sizeof(buf), m_local_perms);
    if (r < 0 && r != -ENODATA) {
      derr << ": failed to look for changes of the snapshots of dir_root="
           << registry->dir_root << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    seq = ceph_ll_snap_seq(m_local_mount, registry->live_dir.get());
  }
  if (seq == 0 || seq != registry->snap_seq) {
    int r = check_snapshot(registry->dir_root, snap, registry->get_diff_base());
    if (r < 0) {
      return r;
    }
    registry->snap_seq = seq;
  }
  registry->snap_seen = now;
  return 0;
}

void PeerReplayer::inc_sync_bytes(SnapSyncStat &sync_stat, uint64_t b) {
  sync_stat.sync_bytes += b;
  if (m_perf_counters) {
    m_perf_counters->inc(l_cephfs_mirror_peer_replayer_sync_bytes, b);
  }
}

int PeerReplayer::sync_attributes(std::shared_ptr<SyncEntry> &cur_entry,
                                  const FHandles &fh) {
  int r = 0;
  if ((cur_entry->change_mask & CEPH_STATX_UID) ||
      (cur_entry->change_mask & CEPH_STATX_GID)) {
    r = ceph_chownat(m_remote_mount, fh.r_fd_dir_root, cur_entry->epath.c_str(),
                     cur_entry->stx.stx_uid, cur_entry->stx.stx_gid,
                     AT_SYMLINK_NOFOLLOW);
    if (r < 0) {
      derr << ": failed to chown remote directory=" << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  }

  if ((cur_entry->change_mask & CEPH_STATX_MODE)) {
    r = ceph_chmodat(m_remote_mount, fh.r_fd_dir_root, cur_entry->epath.c_str(),
                     cur_entry->stx.stx_mode & ~S_IFMT, AT_SYMLINK_NOFOLLOW);
    if (r < 0) {
      derr << ": failed to chmod remote directory=" << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  }

  if (!cur_entry->is_directory() &&
      (cur_entry->change_mask & CEPH_STATX_MTIME)) {
    struct timespec times[] = {
        {cur_entry->stx.stx_atime.tv_sec, cur_entry->stx.stx_atime.tv_nsec},
        {cur_entry->stx.stx_mtime.tv_sec, cur_entry->stx.stx_mtime.tv_nsec}};
    r = ceph_utimensat(m_remote_mount, fh.r_fd_dir_root,
                       cur_entry->epath.c_str(), times, AT_SYMLINK_NOFOLLOW);
    if (r < 0) {
      derr << ": failed to change [am]time on remote directory="
           << cur_entry->epath << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  }
  return 0;
}

int PeerReplayer::_remote_mkdir(std::shared_ptr<SyncEntry> &cur_entry,
                                const FHandles &fh,
                                std::shared_ptr<SnapSyncStat> &sync_stat,
                                LocalSyncStat *local_stat) {
  int r =
      ceph_mkdirat(m_remote_mount, fh.r_fd_dir_root, cur_entry->epath.c_str(),
                   cur_entry->stx.stx_mode & ~S_IFDIR);
  if (r < 0 && r != -EEXIST) {
    derr << ": failed to create remote directory=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (r == 0) {
    local_stat->inc_dir_created_count(sync_stat->current_stat,
                                      stat_flush_counter_gap);
  }
  return 0;
}

void SyncMechanism::reset_inode() {
  cur_entry->fh.ll_info.c_info.parent = fh.ll_info.c_info.parent;
  cur_entry->fh.ll_info.c_info.path = cur_entry->epath;
  cur_entry->fh.ll_info.c_info.inode = nullptr;
  cur_entry->fh.ll_info.c_info.gap = true;

  cur_entry->fh.ll_info.p_info.parent = fh.ll_info.p_info.parent;
  cur_entry->fh.ll_info.p_info.path = cur_entry->epath;
  cur_entry->fh.ll_info.p_info.inode = nullptr;
  cur_entry->fh.ll_info.p_info.gap = true;

  cur_entry->fh.ll_info.r_info.parent = fh.ll_info.r_info.parent;
  cur_entry->fh.ll_info.r_info.path = cur_entry->epath;
  cur_entry->fh.ll_info.r_info.inode = nullptr;
  cur_entry->fh.ll_info.r_info.gap = true;
  has_reset_inode = true;
}

int SyncMechanism::ll_remote_mkdir() {
  int r = replayer->ll_reduce_gap(replayer->m_remote_mount,
                                  cur_entry->fh.ll_info.r_info,
                                  replayer->m_remote_perms);
  if (r < 0) {
    derr << ": failed to reduce gap for remote cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
  }
  r = 0;
  InodeRawPtr raw_inode = nullptr;
  struct ceph_statx rstx;
  r = ceph_ll_mkdir(replayer->m_remote_mount,
                    cur_entry->fh.ll_info.r_info.parent->inode.get(),
                    cur_entry->fh.ll_info.r_info.path.c_str(),
                    cur_entry->stx.stx_mode & ~S_IFDIR, &raw_inode, &rstx, 0,
                    replayer->sync_flags, replayer->m_remote_perms);
  if (r < 0) {
    return r;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(raw_inode != nullptr);
  }
  cur_entry->fh.ll_info.r_info.inode =
      create_inode_shared_ptr(replayer->m_remote_mount, raw_inode);
  local_stat->inc_dir_created_count(sync_stat->current_stat,
                                    replayer->stat_flush_counter_gap);
  // dout(0) << ": --->" << cur_entry->epath << dendl;
  return 0;
}

int PeerReplayer::remote_mkdir(std::shared_ptr<SyncEntry> &cur_entry,
                               const FHandles &fh,
                               std::shared_ptr<SnapSyncStat> &sync_stat,
                               LocalSyncStat* local_stat) {
  dout(10) << ": remote epath=" << cur_entry->epath << dendl;
  int r = 0;
  /*
    We know that if it is not create fresh and purge remote
    then remote already has the dir entry, we just need to
    sync_attributes, thus saving a ceph_mkdirat call.
  */
  // if (cur_entry->create_fresh() || cur_entry->purge_remote()) {
  r = _remote_mkdir(cur_entry, fh, sync_stat, local_stat);
  if (r < 0) {
    return r;
  }
  // }

  r = sync_attributes(cur_entry, fh);
  return r;
}

#define NR_IOVECS 4 // # iovecs
#define IOVEC_SIZE (1024 * 1024) // buffer size for each iovec
static constexpr auto SNAP_CHECK_INTERVAL = std::chrono::seconds(10);

int FileSyncMechanism::ll_copy_to_remote() {
  // dout(0) << ": 1--->" << cur_entry->epath << dendl;
  uint64_t total_read = 0, total_wrote = 0;
  int r = 0;
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::BACKOFF_CHECK1;
  if (replayer->should_backoff(registry, &r)) {
    return r;
  }
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_OPEN_LOCAL;
  FhRawPtr fh_raw = nullptr;
  InodeRawPtr inode_raw = nullptr;
  struct ceph_statx cstx;
  if (!replayer->turn_off_assert && !has_reset_inode) {
    ceph_assert(cur_entry->fh.ll_info.c_info.inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.c_info.gap);
  }
  // dout(0) << ": --->" << cur_entry->epath
  //         << ", in=" << cur_entry->fh.ll_info.c_inode.get() << dendl;
  if (cur_entry->fh.ll_info.c_info.inode == nullptr) {
    r = replayer->ll_reduce_gap(replayer->m_local_mount,
                                cur_entry->fh.ll_info.c_info,
                                replayer->m_local_perms);
    if (r < 0) {
      derr << ": failed to reduce gap for local cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    if (!replayer->turn_off_assert) {
      ceph_assert(cur_entry->fh.ll_info.c_info.parent != nullptr);
      ceph_assert(cur_entry->fh.ll_info.c_info.parent->inode != nullptr);
      ceph_assert(!cur_entry->fh.ll_info.c_info.gap);
    }
    r = ceph_ll_create(replayer->m_local_mount,
                       cur_entry->fh.ll_info.c_info.parent->inode.get(),
                       cur_entry->fh.ll_info.c_info.path.c_str(), 0,
                       O_RDONLY | O_NOFOLLOW, &inode_raw, &fh_raw, &cstx, 0,
                       replayer->sync_flags, replayer->m_local_perms);
    if (r < 0) {
      derr << ": failed to create file handle for local cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    if (!replayer->turn_off_assert) {
      ceph_assert(inode_raw != nullptr);
    }
    cur_entry->fh.ll_info.c_info.inode =
        create_inode_shared_ptr(replayer->m_local_mount, inode_raw);
  } else {
    r = ceph_ll_open(replayer->m_local_mount,
                     cur_entry->fh.ll_info.c_info.inode.get(),
                     O_RDONLY | O_NOFOLLOW, &fh_raw, replayer->m_local_perms);
    if (r < 0) {
      derr << ": failed to open cur snapshot's file path="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(fh_raw != nullptr);
  }
  FhUniquePtr l_fh = create_fh_unique_ptr(replayer->m_local_mount, fh_raw);
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_OPEN_REMOTE;

  // O_TRUNC is also there for the size and the mtime.  With the old ones, a file
  // with half of the new data would look like a good copy of the old version, and
  // that version can come back.  The MDS sets them before we can write.
  struct ceph_statx rstx;
  fh_raw = nullptr;
  inode_raw = nullptr;
  if (cur_entry->fh.ll_info.r_info.inode == nullptr) {
    ll_populate_remote_inode_with_diff_base();
  }
  if (cur_entry->fh.ll_info.r_info.inode == nullptr) {
    r = replayer->ll_reduce_gap(replayer->m_remote_mount,
                                cur_entry->fh.ll_info.r_info,
                                replayer->m_remote_perms);
    if (r < 0) {
      derr << ": failed to reduce gap for remote cur entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    if (!replayer->turn_off_assert) {
      ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
      ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
      ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
    }
    inode_raw = nullptr;
    r = ceph_ll_create(
        replayer->m_remote_mount,
        cur_entry->fh.ll_info.r_info.parent->inode.get(),
        cur_entry->fh.ll_info.r_info.path.c_str(), cur_entry->stx.stx_mode,
        O_CREAT | O_WRONLY | O_NOFOLLOW | O_TRUNC, &inode_raw, &fh_raw, &rstx,
        0, replayer->sync_flags, replayer->m_remote_perms);
    if (r < 0) {
      derr << ": failed to create remote file path="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    if (!replayer->turn_off_assert) {
      ceph_assert(inode_raw != nullptr);
    }
    cur_entry->fh.ll_info.r_info.inode =
        create_inode_shared_ptr(replayer->m_remote_mount, inode_raw);
  } else {
    r = ceph_ll_open(replayer->m_remote_mount,
                     cur_entry->fh.ll_info.r_info.inode.get(),
                     O_WRONLY | O_NOFOLLOW | O_TRUNC,
                     &fh_raw, replayer->m_remote_perms);
    if (r < 0) {
      derr << ": failed to open remote file path="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(fh_raw != nullptr);
  }
  FhUniquePtr r_fh = create_fh_unique_ptr(replayer->m_remote_mount, fh_raw);
  if (!file_worker->buffer) {
    file_worker->buffer.reset(new char[NR_IOVECS * IOVEC_SIZE]);
  }
  char *ptr = file_worker->buffer.get();
  auto last_check = ceph::mono_clock::now();
  struct iovec iov[NR_IOVECS];
  while (true) {
    r = 0;
    file_worker->state = FileMirrorPool::FileWorker::ThreadState::BACKOFF_CHECK2;
    if (replayer->should_backoff(registry, &r)) {
      return r;
    }
    for (int i = 0; i < NR_IOVECS; ++i) {
      iov[i].iov_base = ptr + IOVEC_SIZE * i;
      iov[i].iov_len = IOVEC_SIZE;
    }
    file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_READ;
    r = ceph_ll_readv(replayer->m_local_mount, l_fh.get(), iov, NR_IOVECS, -1);
    if (r < 0) {
      derr << ": failed to read from local file="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    if (r == 0) {
      break;
    }
    total_read += r;
    int iovs = (int)(r / IOVEC_SIZE);
    int t = r % IOVEC_SIZE;
    if (t) {
      iov[iovs].iov_len = t;
      ++iovs;
    }
    int len = r;
    file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_WRITE;
    r = ceph_ll_writev(replayer->m_remote_mount, r_fh.get(), iov, iovs, -1);
    if (r >= 0 && r != len) {
      r = -EIO;
    }
    if (r < 0) {
      derr << ": failed to write into remote file="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    total_wrote += r;
    file_worker->bytes_synced = total_wrote;

    // see below, but do not find out only at the end of a big file
    auto now = ceph::mono_clock::now();
    if (now - last_check > SNAP_CHECK_INTERVAL) {
      last_check = now;
      r = replayer->check_current_snapshot(registry, fh.m_current, now);
      if (r < 0) {
        return r;
      }
    }
  }
  auto read_done = ceph::mono_clock::now();

  // Only the data.  synchronize() waits for the metadata of all files together,
  // before it takes the snapshot.
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_FSYNC;
  r = ceph_ll_fsync(replayer->m_remote_mount, r_fh.get(), 1);
  if (r < 0) {
    derr << ": failed to sync remote file path="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }

  // From here on the remote file looks like the local one, and nobody would copy
  // it again.  Be sure that the data is right.
  r = replayer->check_current_snapshot(registry, fh.m_current, read_done);
  if (r < 0) {
    derr << ": snapshot is gone, not using the data for remote file path="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  r = ll_refresh_cur_stat();
  if (r < 0) {
    return r;
  }
  if (total_read != cur_entry->stx.stx_size) {
    derr << ": got " << total_read << " bytes from local file="
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << " with a size of " << cur_entry->stx.stx_size << dendl;
    return -EIO;
  }

  // Close it before the mtime is set.  Otherwise, a sync of another directory could
  // flush the mtime while we still have the caps for writing.  If this daemon dies then,
  // the MDS recovers the file when it closes the session, and the file gets the time
  // of the write.
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_FTRUNC;
  r_fh.reset();
  r = ll_update_remote_stat(true);
  if (r < 0) {
    derr << ": failed to populate low level stat of remote cur entry"
            "entry= "
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  replayer->inc_sync_bytes(*sync_stat, total_wrote);
  return 0;
}

// The attributes come from the listing of the directory.  The client may have got
// newer ones when it has opened the file.  This does not ask the MDS.
int FileSyncMechanism::ll_refresh_cur_stat() {
  int r = ceph_ll_getattr(
      replayer->m_local_mount, cur_entry->fh.ll_info.c_info.inode.get(),
      &cur_entry->stx,
      CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID | CEPH_STATX_SIZE |
          CEPH_STATX_MTIME,
      AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC, replayer->m_local_perms);
  if (r < 0) {
    derr << ": failed to gather low level stat of cur snapshot's cur entry= "
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << ": " << cpp_strerror(r) << dendl;
  }
  return r;
}

int PeerReplayer::copy_to_remote(std::shared_ptr<SyncEntry> &cur_entry,
                                 DirRegistry *registry, const FHandles &fh,
                                 FileMirrorPool::FileWorker *file_worker) {
  dout(10) << ": dir_root=" << registry->dir_root
           << ", epath=" << cur_entry->epath << dendl;
  uint64_t total_read = 0, total_wrote = 0;
  int r = 0;


  file_worker->state = FileMirrorPool::FileWorker::ThreadState::BACKOFF_CHECK1;
  if (should_backoff(registry, &r)) {
    dout(0) << ": backing off r=" << r << dendl;
    return r;
  }

  int l_fd;
  int r_fd;
  void *ptr;
  struct iovec iov[NR_IOVECS];

  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_OPEN_LOCAL;
  r = ceph_openat(m_local_mount, fh.c_fd, cur_entry->epath.c_str(),
                      O_RDONLY | O_NOFOLLOW, 0);
  if (r < 0) {
    derr << ": failed to open local file path=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }

  l_fd = r;
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_OPEN_REMOTE;
  r = ceph_openat(m_remote_mount, fh.r_fd_dir_root, cur_entry->epath.c_str(),
                  O_CREAT | O_TRUNC | O_WRONLY | O_NOFOLLOW,
                  cur_entry->stx.stx_mode);
  if (r < 0) {
    derr << ": failed to create remote file path=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    goto close_local_fd;
  }

  r_fd = r;
  ptr = malloc(NR_IOVECS * IOVEC_SIZE);
  if (!ptr) {
    r = -ENOMEM;
    derr << ": failed to allocate memory" << dendl;
    goto close_remote_fd;
  }

  while (true) {
    file_worker->state = FileMirrorPool::FileWorker::ThreadState::BACKOFF_CHECK2;
    if (should_backoff(registry, &r)) {
      dout(0) << ": backing off r=" << r << dendl;
      break;
    }

    for (int i = 0; i < NR_IOVECS; ++i) {
      iov[i].iov_base = (char *)ptr + IOVEC_SIZE * i;
      iov[i].iov_len = IOVEC_SIZE;
    }

    file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_READ;

    r = ceph_preadv(m_local_mount, l_fd, iov, NR_IOVECS, -1);
    if (r < 0) {
      derr << ": failed to read local file path=" << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      break;
    }
    if (r == 0) {
      break;
    }
    total_read += r;
    dout(20) << ": successfully read " << total_read << " bytes from local"
             << cur_entry->epath << dendl;

    int iovs = (int)(r / IOVEC_SIZE);
    int t = r % IOVEC_SIZE;
    if (t) {
      iov[iovs].iov_len = t;
      ++iovs;
    }

    file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_WRITE;

    r = ceph_pwritev(m_remote_mount, r_fd, iov, iovs, -1);
    if (r < 0) {
      derr << ": failed to write remote file path=" << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      break;
    }
    total_wrote += r;
    file_worker->bytes_synced = total_wrote;
    dout(20) << ": successfully wrote " << total_wrote << " bytes to remote "
             << cur_entry->epath << dendl;
  }

  if (r == 0) {
    file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_FSYNC;
    r = ceph_fsync(m_remote_mount, r_fd, 0);
    if (r < 0) {
      derr << ": failed to sync data for file path=" << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
    }
  }
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FREE_BUFFER;
  free(ptr);

close_remote_fd:
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_CLOSE_REMOTE;
  if (ceph_close(m_remote_mount, r_fd) < 0) {
    derr << ": failed to close remote fd path=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    r = -EINVAL;
  }

close_local_fd:
  file_worker->state = FileMirrorPool::FileWorker::ThreadState::FILE_CLOSE_LOCAL;
  if (ceph_close(m_local_mount, l_fd) < 0) {
    derr << ": failed to close local fd path=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    r = -EINVAL;
  }
  // dout(0) << ": file transfer finished-->" << cur_entry->epath << dendl;
  return r == 0 ? 0 : r;
}

void PeerReplayer::enqueue_file_transfer(
    FileSyncMechanism *syncm, DirRegistry *registry,
    std::shared_ptr<SnapSyncStat> &sync_stat,
    std::queue<FileSyncMechanism *> *local_batch) {
  if (reset_inode_before_submission) {
    syncm->reset_inode();
  }
  if (enable_local_batching && local_batch) {
    // do not collect files while the threads that copy them have nothing to do
    local_batch->push(syncm);
    if (local_batch->size() >= local_batch_size || file_mirror_pool.is_hungry()) {
      file_mirror_pool.sync_file_data(local_batch,
                                      registry->get_file_sync_queue_idx());
    }
    return;
  }
  file_mirror_pool.sync_file_data(syncm, registry->get_file_sync_queue_idx());
}

int SyncMechanism::ll_unlink_cur_file_entry() {
  int r = replayer->ll_reduce_gap(replayer->m_remote_mount,
                                  cur_entry->fh.ll_info.r_info,
                                  replayer->m_remote_perms);
  if (r < 0) {
    derr << ": failed to reduce gap for remote cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
  }
  r = ceph_ll_unlink(replayer->m_remote_mount,
                     cur_entry->fh.ll_info.r_info.parent->inode.get(),
                     cur_entry->fh.ll_info.r_info.path.c_str(),
                     replayer->m_remote_perms);
  if (r < 0 && r != -ENOENT) {
    return r;
  }
  cur_entry->fh.ll_info.r_info.inode = nullptr;
  if (fh.p_mnt == replayer->m_remote_mount) {
    cur_entry->fh.ll_info.p_info.inode = nullptr;
  }
  local_stat->inc_files_deleted_count(sync_stat->current_stat,
                                      replayer->stat_flush_counter_gap);
  // dout(0) << ": --->" << cur_entry->epath << dendl;
  return 0;
}

int SyncMechanism::ll_remote_file_op() {
  struct ceph_statx& cstx = cur_entry->stx;
  struct ceph_statx& pstx = cur_entry->pstx;
  // if (S_ISREG(cstx.stx_mode)) {
  //   dout(0) << ": file--->" << cur_entry->epath << dendl;
  // } else if (S_ISLNK(cstx.stx_mode)) {
  //   dout(0) << ": link--->" << cur_entry->epath << dendl;
  // }
  bool need_data_sync =
      cur_entry->create_fresh() || cur_entry->purge_remote() ||
      (cstx.stx_mtime != pstx.stx_mtime) || (cstx.stx_size != pstx.stx_size) ||
      (cur_entry->replaced() && fh.p_mnt == replayer->m_local_mount) ||
      ll_may_be_replaced_file();

  dout(10) << ": dir_root=" << registry->dir_root
           << ", epath=" << cur_entry->epath
           << ", need_data_sync=" << need_data_sync << dendl;
  int r = 0;
  if (need_data_sync) {
    if (S_ISREG(cstx.stx_mode)) {
      FileSyncMechanism *syncm =
          new FileSyncMechanism(replayer->m_local_mount, std::move(cur_entry),
                                registry, sync_stat, fh, replayer);
      replayer->enqueue_file_transfer(syncm, registry, sync_stat, local_batch);
      return 0;
    } else if (S_ISLNK(cstx.stx_mode)) {
      char *target = (char *)alloca(cstx.stx_size + 1);
      if (!replayer->turn_off_assert) {
        ceph_assert(cur_entry->fh.ll_info.c_info.inode != nullptr);
      }
      r = ceph_ll_readlink(replayer->m_local_mount,
                           cur_entry->fh.ll_info.c_info.inode.get(), target,
                           cstx.stx_size, replayer->m_local_perms);
      if (r < 0) {
        derr << "failed to do low level readlink of local current snapshot's "
                "cur entry="
             << abs_path(registry->dir_root, cur_entry->epath,
                         fh.m_current.first, replayer->m_cct)
             << ": " << cpp_strerror(r) << dendl;
        return r;
      }
      target[r] = '\0';

      // A symlink cannot be changed.  Remove the old one, if there is one.
      bool may_exist = !cur_entry->create_fresh();
      struct ceph_statx rstx;
      InodeRawPtr link_raw = nullptr;
      while (true) {
        r = may_exist ? ll_unlink_cur_file_entry()
                      : replayer->ll_reduce_gap(replayer->m_remote_mount,
                                                cur_entry->fh.ll_info.r_info,
                                                replayer->m_remote_perms);
        if (r < 0) {
          derr << "failed to do low level unlink of remote symlink cur entry="
               << abs_path(registry->dir_root, cur_entry->epath) << ": "
               << cpp_strerror(r) << dendl;
          return r;
        }
        if (!replayer->turn_off_assert) {
          ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
          ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
          ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
        }
        r = ceph_ll_symlink(replayer->m_remote_mount,
                            cur_entry->fh.ll_info.r_info.parent->inode.get(),
                            cur_entry->fh.ll_info.r_info.path.c_str(), target,
                            &link_raw, &rstx, 0, replayer->sync_flags,
                            replayer->m_remote_perms);
        if (r == -EEXIST && !may_exist) {
          may_exist = true;
          continue;
        }
        break;
      }
      if (r < 0) {
        derr << ": failed to do low level symlink on remote cur entry="
             << abs_path(registry->dir_root, cur_entry->epath) << ": "
             << cpp_strerror(r) << dendl;
        return r;
      }
      if (!replayer->turn_off_assert) {
        ceph_assert(link_raw != nullptr);
      }
      cur_entry->fh.ll_info.r_info.inode =
          create_inode_shared_ptr(replayer->m_remote_mount, link_raw);
      cur_entry->change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
      sync_stat->current_stat.inc_symlink_synced_count();
    } else {
      dout(5) << ": skipping entry=" << cur_entry->epath
              << ": unsupported mode=" << cstx.stx_mode << dendl;
      return 0;
    }
  }
  r = ll_update_remote_stat();
  if (r < 0) {
    derr << ": failed to populate low level stat of remote cur entry"
            "entry= "
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  return 0;
}

int PeerReplayer::remote_file_op(std::shared_ptr<SyncEntry> &cur_entry,
                                 DirRegistry *registry,
                                 std::shared_ptr<SnapSyncStat> &sync_stat,
                                 LocalSyncStat *local_stat, const FHandles &fh,
                                 std::queue<FileSyncMechanism *> *local_batch) {
  bool need_data_sync = cur_entry->create_fresh() ||
                        cur_entry->purge_remote() ||
                        ((cur_entry->change_mask & CEPH_STATX_SIZE) > 0) ||
                        (((cur_entry->change_mask & CEPH_STATX_MTIME) > 0));

  dout(10) << ": dir_root=" << registry->dir_root
           << ", epath=" << cur_entry->epath
           << ", need_data_sync=" << need_data_sync
           << ", stat_change_mask=" << cur_entry->change_mask << dendl;

  int r;
  if (need_data_sync) {
    if (S_ISREG(cur_entry->stx.stx_mode)) {
      FileSyncMechanism *syncm = new FileSyncMechanism(
          m_local_mount, std::move(cur_entry), registry, sync_stat, fh, this);
      enqueue_file_transfer(syncm, registry, sync_stat, local_batch);
      return 0;
    } else if (S_ISLNK(cur_entry->stx.stx_mode)) {
      // free the remote link before relinking
      r = ceph_unlinkat(m_remote_mount, fh.r_fd_dir_root,
                        cur_entry->epath.c_str(), 0);
      if (r < 0 && r != -ENOENT) {
        derr << ": failed to remove remote symlink=" << cur_entry->epath << ": "
             << cpp_strerror(r) << dendl;
        return r;
      }
      char *target = (char *)alloca(cur_entry->stx.stx_size + 1);
      r = ceph_readlinkat(m_local_mount, fh.c_fd, cur_entry->epath.c_str(),
                          target, cur_entry->stx.stx_size);
      if (r < 0) {
        derr << ": failed to readlink local path=" << cur_entry->epath << ": "
             << cpp_strerror(r) << dendl;
        return r;
      }

      target[cur_entry->stx.stx_size] = '\0';
      r = ceph_symlinkat(m_remote_mount, target, fh.r_fd_dir_root,
                         cur_entry->epath.c_str());
      if (r < 0 && r != -EEXIST) {
        derr << ": failed to symlink remote path=" << cur_entry->epath
             << " to target=" << target << ": " << cpp_strerror(r) << dendl;
        return r;
      }
      cur_entry->change_mask =
          (CEPH_STATX_MODE | CEPH_STATX_SIZE | CEPH_STATX_UID | CEPH_STATX_GID |
           CEPH_STATX_MTIME);
    } else {
      dout(5) << ": skipping entry=" << cur_entry->epath
              << ": unsupported mode=" << cur_entry->stx.stx_mode << dendl;
      return 0;
    }
  }

  unsigned int all_change =
      (CEPH_STATX_MODE | CEPH_STATX_SIZE | CEPH_STATX_UID | CEPH_STATX_GID |
       CEPH_STATX_MTIME);
  r = sync_attributes(cur_entry, fh);
  if (r < 0) {
    return r;
  }
  if (cur_entry->change_mask & all_change) {
    local_stat->inc_files_attr_synced_count(sync_stat->current_stat,
                                            stat_flush_counter_gap);
  } else {
    local_stat->inc_files_skipped_count(sync_stat->current_stat,
                                        stat_flush_counter_gap);
  }
  
  return 0;
}

// Deletes a file, or starts to delete a directory.  In the second case *pending
// is set, and the last child that goes also removes the directory.
int LL_DeleteMechanism::delete_entry(bool *pending) {
  *pending = false;
  int r = 0;
  if (replayer->should_backoff(registry, &r)) {
    return r;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
  }
  if (cur_entry->not_listed) {
    // The MDS leaves out the names that it cannot open, for example a hard link to a
    // damaged inode.  Only a lookup returns the error.  Be sure that it is really gone:
    // ours may be the last good copy.  (This does not help if the directory or the entry
    // itself is damaged.  The MDS says ENOENT for them, also in a lookup.)
    struct ceph_statx cstx;
    r = replayer->ll_open_inode(replayer->m_local_mount,
                                cur_entry->fh.ll_info.c_info, cstx, 0,
                                replayer->m_local_perms);
    if (r != -ENOENT) {
      std::string reason = "the listing of snapshot '" + fh.m_current.first +
                           "' does not have '" + cur_entry->epath +
                           "', but a lookup says: " +
                           (r < 0 ? cpp_strerror(r) : "it is there");
      derr << ": not deleting remote cur entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": " << reason
           << dendl;
      sync_stat->update([&] { sync_stat->last_failed_reason = reason; });
      return r < 0 ? r : -EIO;
    }
  }
  int unlink_r = 0;
  if (cur_entry->prev_d_type != DT_DIR) {
    unlink_r = ll_unlink_cur_file_entry();
    if (unlink_r == 0) {
      return 0;
    }
    // is it a directory?
  }
  r = ll_populate_remote_inode();
  if (r == 0) {
    if (!replayer->turn_off_assert) {
      ceph_assert(cur_entry->fh.ll_info.r_info.inode != nullptr);
      ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
    }
    r = replayer->ll_open_dirp(replayer->m_remote_mount,
                               cur_entry->fh.ll_info.r_info.inode,
                               cur_entry->udirp, replayer->m_remote_perms);
  }
  if (r == -ENOENT) {
    return 0;
  }
  if (r == -ENOTDIR || r == -ELOOP) {
    r = unlink_r < 0 ? unlink_r : ll_unlink_cur_file_entry();
  }
  if (r < 0) {
    derr << ": failed to delete remote cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (cur_entry->udirp == nullptr) {
    return 0; // it was a file
  }

  *pending = true;
  auto node = std::make_shared<PeerReplayer::DeleteNode>(
      parent, cur_entry->epath, cur_entry->fh.ll_info.r_info, std::move(then));
  struct dirent de;
  struct ceph_statx rstx;
  while (true) {
    if (replayer->should_backoff(registry, &r)) {
      break;
    }
    InodeRawPtr r_inode_raw = nullptr;
    r = ceph_readdirplus_r(
        replayer->m_remote_mount, cur_entry->udirp.get(), &de, &rstx, 0,
        AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC, &r_inode_raw);
    if (r < 0) {
      derr << ": failed to read remote cur entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      break;
    }
    if (r == 0) {
      break;
    }
    auto d_name = std::string(de.d_name);
    if (d_name == "." || d_name == "..") {
      ceph_ll_forget(replayer->m_remote_mount, r_inode_raw, 1);
      continue;
    }
    std::shared_ptr<PeerReplayer::SyncEntry> d_entry =
        std::make_shared<PeerReplayer::SyncEntry>(
            std::move(entry_path(cur_entry->epath, d_name)));
    d_entry->rollout(cur_entry->fh, d_name, replayer);
    d_entry->prev_d_type = (int)de.d_type;
    if (!replayer->turn_off_assert) {
      ceph_assert(r_inode_raw != nullptr);
    }
    d_entry->fh.ll_info.r_info.inode =
        create_inode_shared_ptr(replayer->m_remote_mount, r_inode_raw);
    ++node->pending;
    registry->sync_pool->delete_anyway(
        new LL_DeleteMechanism(replayer->m_local_mount, std::move(d_entry),
                               registry, sync_stat, fh, replayer, node),
        local_stat, local_batch);
  }
  cur_entry->udirp = nullptr;
  if (r < 0) {
    node->failed = true;
  }
  put_node(std::move(node)); // the listing is done
  return r < 0 ? r : 0;
}

// A child of the directory is gone, or cannot be deleted.
void LL_DeleteMechanism::put_node(
    std::shared_ptr<PeerReplayer::DeleteNode> node) {
  while (node && --node->pending == 0) {
    if (!node->failed) {
      int r = ceph_ll_rmdir(replayer->m_remote_mount,
                            node->r_info.parent->inode.get(),
                            node->r_info.path.c_str(),
                            replayer->m_remote_perms);
      if (r < 0 && r != -ENOENT) {
        derr << "failed to do low level rmdir of remote cur entry="
             << abs_path(registry->dir_root, node->epath) << ": "
             << cpp_strerror(r) << dendl;
        registry->set_failed(r);
        node->failed = true;
      } else {
        local_stat->inc_dir_deleted_count(sync_stat->current_stat,
                                          replayer->stat_flush_counter_gap);
        run_next(node->then);
      }
    }
    if (node->failed && node->parent) {
      node->parent->failed = true;
    }
    auto next = node->parent;
    node = std::move(next);
  }
}

void LL_DeleteMechanism::run_next(std::unique_ptr<SyncMechanism> &next) {
  if (next) {
    registry->sync_pool->sync_anyway(next.release(), local_stat, local_batch);
  }
}

PeerReplayer::DeleteNode::DeleteNode(
    const std::shared_ptr<DeleteNode> &parent, const std::string &epath,
    const FHandles::LL_Fhandle_Info::InodeInfo &r_info,
    std::unique_ptr<SyncMechanism> &&then)
    : parent(parent), epath(epath), r_info(r_info), then(std::move(then)) {}

PeerReplayer::DeleteNode::~DeleteNode() {}

int PeerReplayer::cleanup_remote_entry(const std::string &epath,
                                       DirRegistry *registry,
                                       const FHandles &fh,
                                       std::shared_ptr<SnapSyncStat> &sync_stat,
                                       LocalSyncStat* local_stat,
                                       int not_dir) {
  dout(20) << ": dir_root=" << registry->dir_root << ", epath=" << epath
           << dendl;
  int r = 0;
  /*
    not_dir is a hint whether in the base state it's directory or not.
    This hint works always.
  */
  if (not_dir == 1) {
    r = ceph_unlinkat(m_remote_mount, fh.r_fd_dir_root, epath.c_str(), 0);
    if (r < 0 && r != -ENOENT && r != -EISDIR) {
      derr << ": failed to remove remote entry=" << epath << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    if (r == -ENOENT) {
      dout(10) << ": entry already removed=" << epath << dendl;
      return r;
    }
    if (r == 0) {
      local_stat->inc_files_deleted_count(sync_stat->current_stat,
                                          stat_flush_counter_gap);
      return r;
    }
  }

  r = 0;
  struct ceph_statx tstx;
  r = ceph_statxat(m_remote_mount, fh.r_fd_dir_root, epath.c_str(), &tstx,
                   CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                       CEPH_STATX_SIZE | CEPH_STATX_MTIME,
                   sync_flags);
  if (r == -ENOENT) {
    dout(10) << ": entry already removed=" << epath << dendl;
    return r;
  }
  if (r < 0) {
    derr << ": failed to remove remote entry=" << epath << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }

  /*
    if the hint didn't work(it should work always but for the sanity check), 
    that means we thought it as a directory in base state, our goal is to 
    just clean it up. No matter it's file or directory.
  */
  if (!S_ISDIR(tstx.stx_mode)) {
    r = ceph_unlinkat(m_remote_mount, fh.r_fd_dir_root, epath.c_str(), 0);
    if (r < 0) {
      derr << ": failed to remove remote entry=" << epath << ": "
           << cpp_strerror(r) << dendl;
    }
    local_stat->inc_files_deleted_count(sync_stat->current_stat,
                                        stat_flush_counter_gap);
    return r;
  }

  ceph_dir_result *tdirp;
  r = opendirat(m_remote_mount, fh.r_fd_dir_root, epath, AT_SYMLINK_NOFOLLOW,
                &tdirp);
  if (r < 0) {
    derr << ": failed to open remote directory=" << epath << ": "
        << cpp_strerror(r) << dendl;
    return r;
  }

  std::stack<SyncEntry> rm_stack;
  rm_stack.emplace(SyncEntry(epath, tdirp, tstx));
  while (!rm_stack.empty()) {
    if (should_backoff(registry, &r)) {
      dout(0) << ": backing off r=" << r << dendl;
      break;
    }

    dout(20) << ": " << rm_stack.size() << " entries in stack" << dendl;
    std::string e_name;
    auto &entry = rm_stack.top();
    dout(20) << ": top of stack path=" << entry.epath << dendl;
    if (entry.is_directory()) {
      struct ceph_statx stx;
      struct dirent de;
      while (true) {
        r = ceph_readdirplus_r(m_remote_mount, entry.dirp, &de, &stx,
                              CEPH_STATX_MODE,
                              sync_flags, NULL);
        if (r < 0) {
          derr << ": failed to read remote directory=" << entry.epath << dendl;
          break;
        }
        if (r == 0) {
          break;
        }

        auto d_name = std::string(de.d_name);
        if (d_name != "." && d_name != "..") {
          e_name = d_name;
          break;
        }
      }

      if (r == 0) {
        r = ceph_unlinkat(m_remote_mount, fh.r_fd_dir_root, entry.epath.c_str(),
                          AT_REMOVEDIR);
        if (r < 0) {
          derr << ": failed to remove remote directory=" << entry.epath << ": "
              << cpp_strerror(r) << dendl;
          break;
        }
        local_stat->inc_dir_deleted_count(sync_stat->current_stat,
                                          stat_flush_counter_gap);

        dout(10) << ": done for remote directory=" << entry.epath << dendl;
        if (entry.dirp && ceph_closedir(m_remote_mount, entry.dirp) < 0) {
          derr << ": failed to close remote directory=" << entry.epath << dendl;
        }
        rm_stack.pop();
        continue;
      }
      if (r < 0) {
        break;
      }

      auto epath = entry_path(entry.epath, e_name);
      if (S_ISDIR(stx.stx_mode)) {
        ceph_dir_result *dirp;
        r = opendirat(m_remote_mount, fh.r_fd_dir_root, epath,
                      AT_SYMLINK_NOFOLLOW, &dirp);
        if (r < 0) {
          derr << ": failed to open remote directory=" << epath << ": "
              << cpp_strerror(r) << dendl;
          break;
        }
        rm_stack.emplace(SyncEntry(epath, dirp, stx));
      } else {
        rm_stack.emplace(SyncEntry(epath, stx));
      }
    } else {
      r = ceph_unlinkat(m_remote_mount, fh.r_fd_dir_root, entry.epath.c_str(),
                        0);
      if (r < 0) {
        derr << ": failed to remove remote directory=" << entry.epath << ": "
            << cpp_strerror(r) << dendl;
        break;
      }
      dout(10) << ": done for remote file=" << entry.epath << dendl;
      local_stat->inc_files_deleted_count(sync_stat->current_stat,
                                          stat_flush_counter_gap);
      rm_stack.pop();
    }
  }

  while (!rm_stack.empty()) {
    auto &entry = rm_stack.top();
    if (entry.is_directory()) {
      dout(20) << ": closing remote directory=" << entry.epath << dendl;
      if (entry.dirp && ceph_closedir(m_remote_mount, entry.dirp) < 0) {
        derr << ": failed to close remote directory=" << entry.epath << dendl;
      }
    }

    rm_stack.pop();
  }

  return r;
}

int PeerReplayer::should_sync_entry(const std::string &epath, const struct ceph_statx &cstx,
                                    const FHandles &fh, bool *need_data_sync, bool *need_attr_sync) {
  dout(10) << ": epath=" << epath << dendl;

  *need_data_sync = false;
  *need_attr_sync = false;
  struct ceph_statx pstx;
  int r = ceph_statxat(fh.p_mnt, fh.p_fd, epath.c_str(), &pstx,
                       CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                       CEPH_STATX_SIZE | CEPH_STATX_CTIME | CEPH_STATX_MTIME,
                       sync_flags);
  if (r < 0 && r != -ENOENT && r != -ENOTDIR) {
    derr << ": failed to stat prev entry= " << epath << ": " << cpp_strerror(r)
         << dendl;
    return r;
  }

  if (r < 0) {
    // inode does not exist in prev snapshot or file type has changed
    // (file was S_IFREG earlier, S_IFDIR now).
    dout(5) << ": entry=" << epath << ", r=" << r << dendl;
    *need_data_sync = true;
    *need_attr_sync = true;
    return 0;
  }

  dout(10) << ": local cur statx: mode=" << cstx.stx_mode << ", uid=" << cstx.stx_uid
           << ", gid=" << cstx.stx_gid << ", size=" << cstx.stx_size << ", ctime="
           << cstx.stx_ctime << ", mtime=" << cstx.stx_mtime << dendl;
  dout(10) << ": local prev statx: mode=" << pstx.stx_mode << ", uid=" << pstx.stx_uid
           << ", gid=" << pstx.stx_gid << ", size=" << pstx.stx_size << ", ctime="
           << pstx.stx_ctime << ", mtime=" << pstx.stx_mtime << dendl;
  if ((cstx.stx_mode & S_IFMT) != (pstx.stx_mode & S_IFMT)) {
    dout(5) << ": entry=" << epath << " has mode mismatch" << dendl;
    *need_data_sync = true;
    *need_attr_sync = true;
  } else {
    *need_data_sync = (cstx.stx_size != pstx.stx_size) || (cstx.stx_mtime != pstx.stx_mtime);
    *need_attr_sync = (cstx.stx_ctime != pstx.stx_ctime);
  }

  return 0;
}

int SyncMechanism::ll_propagate_deleted_entries(int &cache_size) {
  // dout(0) << ": --->" << cur_entry->epath << dendl;
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.p_info.inode != nullptr);
    ceph_assert(cur_entry->fh.ll_info.c_info.inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.p_info.gap);
    ceph_assert(!cur_entry->fh.ll_info.c_info.gap);
    ceph_assert(cur_entry->udirp != nullptr);
  }
  int r = 0;
  DirUniquePtr udirp;
  r = replayer->ll_open_dirp(fh.p_mnt, cur_entry->fh.ll_info.p_info.inode,
                             udirp, fh.ll_info.p_perms);
  if (r < 0) {
    // it was a directory when we have looked at it
    derr << ": failed to open dir of diff base's cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }

  // First the names that the current snapshot has.  This is one listing instead of
  // a lookup for every entry of the diff base, and ll_go_next() can then read the
  // directory from the cache of the client.
  struct dirent de;
  std::unordered_set<std::string> names;
  while (true) {
    if (replayer->should_backoff(registry, &r)) {
      return r;
    }
    r = ceph_readdir_r(replayer->m_local_mount, cur_entry->udirp.get(), &de);
    if (r < 0) {
      derr << ": failed to read dir of local current snapshot's cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    if (r == 0) {
      break;
    }
    names.emplace(de.d_name);
  }
  ceph_rewinddir(replayer->m_local_mount, cur_entry->udirp.get());

  struct ceph_statx pstx;
  cur_entry->cache_map_complete = true;
  while (true) {
    if (replayer->should_backoff(registry, &r)) {
      return r;
    }
    unsigned int extra_flags =
        (cache_size < replayer->max_element_in_cache_per_thread)
            ? ll_prev_stat_mask()
            : 0;
    InodeRawPtr p_inode_raw = nullptr;
    r = ceph_readdirplus_r(
        fh.p_mnt, udirp.get(), &de, &pstx, extra_flags | CEPH_STATX_MODE,
        replayer->get_sync_flags(fh.p_mnt), &p_inode_raw);
    if (r < 0) {
      derr << ": failed to read dir of diff base's cur entry="
           << (fh.p_mnt == replayer->m_remote_mount
                   ? abs_path(registry->dir_root, cur_entry->epath)
                   : abs_path(registry->dir_root, cur_entry->epath,
                              (*fh.m_prev).first, replayer->m_cct))
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    if (r == 0) {
      break;
    }
    std::string d_name = de.d_name;
    if (d_name == "." || d_name == "..") {
      ceph_ll_forget(fh.p_mnt, p_inode_raw, 1);
      continue;
    }
    if (!replayer->turn_off_assert) {
      ceph_assert(p_inode_raw != nullptr);
    }
    InodeSharedPtr p_inode = create_inode_shared_ptr(fh.p_mnt, p_inode_raw);
    if (!names.count(d_name)) {
      dout(5) << ": entry=" << d_name << " missing in current snapshot"
              << dendl;
      std::shared_ptr<PeerReplayer::SyncEntry> d_entry =
          std::make_shared<PeerReplayer::SyncEntry>(
              std::move(entry_path(cur_entry->epath, d_name)));
      d_entry->rollout(cur_entry->fh, d_name, replayer);
      d_entry->prev_d_type = (int)de.d_type;
      d_entry->not_listed = true;
      d_entry->fh.ll_info.p_info.inode = std::move(p_inode);
      SyncMechanism *syncm =
          new LL_DeleteMechanism(replayer->m_local_mount, std::move(d_entry),
                                 registry, sync_stat, fh, replayer);
      registry->sync_pool->delete_anyway(syncm, local_stat, local_batch);
    } else if (extra_flags) {
      cur_entry->cache_map[d_name] =
          PeerReplayer::CacheInfo(std::move(p_inode), pstx);
      ++cache_size;
    } else {
      cur_entry->cache_map_complete = false;
    }
  }
  return 0;
}

unsigned int SyncMechanism::ll_cur_stat_mask() const {
  // the ctime tells whether something has happened since the common snapshot
  return CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID | CEPH_STATX_SIZE |
         CEPH_STATX_MTIME |
         (registry->common_info.inode != nullptr ? CEPH_STATX_CTIME : 0);
}

unsigned int SyncMechanism::ll_prev_stat_mask() const {
  // the birth time comes with the mode
  return CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID | CEPH_STATX_SIZE |
         CEPH_STATX_MTIME |
         (fh.p_mnt == replayer->m_remote_mount ? CEPH_STATX_CTIME : 0);
}

// What does the previous snapshot have with the name of the current entry?  If there
// is none, because the remote side is the diff base: the newest one that both sides
// have.  Returns -ENOENT also if it is known to be the same.
int SyncMechanism::ll_stat_in_older_snapshot(struct ceph_statx &pstx) {
  auto older = registry->snapdiff_fh.ll_info.p_info;
  bool changed = cur_entry->replaced();
  if (older.inode == nullptr) {
    older = registry->common_info;
    // a rename changes the ctime, too
    changed = changed ||
              cur_entry->stx.stx_ctime.tv_sec >= registry->common_time;
  }
  if (older.inode == nullptr || !changed) {
    return -ENOENT;
  }
  // ll_do_synchronize() checks that the snapshot is still there after the scan
  registry->looked_into_older = true;
  older.inode = nullptr;
  older.path = cur_entry->epath;
  older.gap = true;
  return replayer->ll_open_inode(
      replayer->m_local_mount, older, pstx,
      CEPH_STATX_MODE | CEPH_STATX_SIZE | CEPH_STATX_MTIME,
      replayer->m_local_perms);
}

// Files are compared with the remote side by size and mtime after a failed sync, to
// not copy them again.  But the remote file can still be the copy of another file that
// had this name before, and happens to have the same size and mtime, e.g. because both
// come from archives that set it.  The same for symlinks.
bool SyncMechanism::ll_may_be_replaced_file() {
  if (S_ISDIR(cur_entry->stx.stx_mode) ||
      fh.p_mnt != replayer->m_remote_mount) {
    return false;
  }

  // A copy has the birth time of its source, see ll_update_remote_stat().
  const struct ceph_statx &cstx = cur_entry->stx;
  const struct ceph_statx &rstx = cur_entry->pstx;
  bool same_birth = false;
  if ((cstx.stx_mask & rstx.stx_mask & CEPH_STATX_BTIME) &&
      (rstx.stx_mask & CEPH_STATX_CTIME) && cstx.stx_btime.tv_sec != 0) {
    same_birth = cstx.stx_btime == rstx.stx_btime;
    if (same_birth && !cur_entry->replaced()) {
      return false;
    }
    // Do not judge the files that others have made: the remote side can also be older
    // than the source, if the direction of the mirror was changed.  As long as there was
    // no snapshot, somebody may have put more files there after our first attempt.  But
    // then they are not older than the source, and not older than that attempt.
    const auto &birth_times = registry->birth_times;
    bool ours = birth_times.is_ours(rstx);
    if (!same_birth && ours &&
        (birth_times.snap_id != 0 || rstx.stx_btime < cstx.stx_btime ||
         (uint64_t)rstx.stx_btime.tv_sec < birth_times.since)) {
      return true;
    }
    // Repair what older versions of the mirror have missed, if somebody has asked for
    // it: this cannot be a copy if nothing has happened to it since there is a source.
    if (!same_birth && !ours && registry->repair && birth_times.known() &&
        !birth_times.seeded && rstx.stx_ctime < cstx.stx_btime) {
      return true;
    }
  }

  struct ceph_statx ostx;
  int r = ll_stat_in_older_snapshot(ostx);
  if (r == -ENOENT || r == -ENOTDIR) {
    return false;
  }
  return r < 0 || ((ostx.stx_mode & S_IFMT) == (cstx.stx_mode & S_IFMT) &&
                   ostx.stx_ino != cstx.stx_ino &&
                   ostx.stx_size == cstx.stx_size &&
                   ostx.stx_mtime == cstx.stx_mtime &&
                   (!same_birth || ostx.stx_btime == cstx.stx_btime));
}

int PeerReplayer::propagate_deleted_entries(
    const std::string &epath, DirRegistry *registry,
    std::shared_ptr<SnapSyncStat> &sync_stat, const FHandles &fh,
    std::unordered_map<std::string, unsigned int> &change_mask_map,
    int &change_mask_map_size, LocalSyncStat *local_stat,
    std::queue<FileSyncMechanism *> *local_batch) {
  dout(10) << ": dir_root=" << registry->dir_root << ", epath=" << epath
           << dendl;
  ceph_dir_result *dirp;
  int r = opendirat(fh.p_mnt, fh.p_fd, epath, AT_SYMLINK_NOFOLLOW, &dirp);
  if (r < 0) {
    if (r == -ELOOP) {
      dout(5) << ": epath=" << epath << " is a symbolic link -- mode sync"
              << " done when traversing parent" << dendl;
      return 0;
    }
    if (r == -ENOTDIR) {
      dout(5) << ": epath=" << epath << " is not a directory -- mode sync"
              << " done when traversing parent" << dendl;
      return 0;
    }
    if (r == -ENOENT) {
      dout(5) << ": epath=" << epath
              << " missing in previous-snap/remote dir-root" << dendl;
    }
    return r;
  }
  struct ceph_statx pstx;
  struct dirent de;
  while (true) {
    if (should_backoff(registry, &r)) {
      dout(0) << ": backing off r=" << r << dendl;
      break;
    }
    unsigned int extra_flags =
        (change_mask_map_size < max_element_in_cache_per_thread)
            ? (CEPH_STATX_UID | CEPH_STATX_GID | CEPH_STATX_SIZE |
               CEPH_STATX_MTIME)
            : 0;
    r = ceph_readdirplus_r(fh.p_mnt, dirp, &de, &pstx,
                           CEPH_STATX_MODE | extra_flags,
                           sync_flags, NULL);

    if (r < 0) {
      derr << ": failed to read directory entries: " << cpp_strerror(r)
           << dendl;
      // flip errno to signal that we got an err (possible the
      // snapshot getting deleted in midst).
      if (r == -ENOENT) {
        r = -EINVAL;
      }
      break;
    }
    if (r == 0) {
      dout(10) << ": reached EOD" << dendl;
      break;
    }
    std::string d_name = std::string(de.d_name);
    if (d_name == "." || d_name == "..") {
      continue;
    }
    auto dpath = entry_path(epath, d_name);

    struct ceph_statx cstx;
    r = ceph_statxat(m_local_mount, fh.c_fd, dpath.c_str(), &cstx,
                     CEPH_STATX_MODE | extra_flags,
                     sync_flags);
    if (r < 0 && r != -ENOENT) {
      derr << ": failed to stat local (cur) directory=" << dpath << ": "
           << cpp_strerror(r) << dendl;
      break;
    }

    bool purge_remote = true;
    bool entry_present = false;
    if (r == 0) {
      // directory entry present in both snapshots -- check inode
      // type
      entry_present = true;
      if ((pstx.stx_mode & S_IFMT) == (cstx.stx_mode & S_IFMT)) {
        dout(5) << ": mode matches for entry=" << d_name << dendl;
        purge_remote = false;
      } else {
        dout(5) << ": mode mismatch for entry=" << d_name << dendl;
      }
    } else {
      dout(5) << ": entry=" << d_name << " missing in current snapshot"
              << dendl;
    }

    if (purge_remote && !entry_present) {
      dout(5) << ": purging remote entry=" << dpath << dendl;
      SyncMechanism *syncm = new DeleteMechanism(
          m_local_mount, std::move(std::make_shared<SyncEntry>(dpath)),
          registry, sync_stat, fh, this, !S_ISDIR(pstx.stx_mode));
      registry->sync_pool->sync_anyway(syncm, local_stat, local_batch);
    } else if (extra_flags) {
      unsigned int change_mask = 0;
      build_change_mask(pstx, cstx, false, purge_remote, change_mask);
      /*
        saving some of change_mask, such that we can avoid doing
        stat in previous snapshot/remote if it is found in the chage_mask map.
        This map is strategically maintained such that we can best use of
        max_element_in_cache_per_thread threshold.
      */
      change_mask_map[d_name] = change_mask;
      ++change_mask_map_size;
    }
  }
  if (dirp) {
    ceph_closedir(fh.p_mnt, dirp);
  }
  return r;
}

int PeerReplayer::ll_open_inode(MountRef mnt, InodeSharedPtr &parent,
                                const std::string &dir_path,
                                InodeSharedPtr &inode_shared,
                                struct ceph_statx &stx, unsigned int want,
                                UserPermRef perms) {
  dout(20) << ": dir_path=" << dir_path << dendl;

  InodeRawPtr inode = nullptr;
  int r = ceph_ll_lookup(mnt, parent.get(), dir_path.c_str(), &inode, &stx,
                         want, get_sync_flags(mnt), perms);
  if (r < 0) {
    inode = nullptr;
    inode_shared = nullptr;
    return r;
  }
  if (!turn_off_assert) {
    ceph_assert(inode != nullptr);
  }
  inode_shared = create_inode_shared_ptr(mnt, inode);
  return 0;
}

int PeerReplayer::ll_reduce_gap(MountRef mnt,
                                FHandles::LL_Fhandle_Info::InodeInfo &info,
                                UserPermRef perms) {
  if (!turn_off_assert) {
    ceph_assert(info.parent != nullptr);
    ceph_assert(info.parent->inode != nullptr);
  }
  if (!info.gap) {
    return 0;
  }
  const std::string dir_path = info.path;
  struct ceph_statx stx;
  int i, j;
  for(j = 0; j < dir_path.size() && dir_path[j] == '/'; ++j);
  for (i = j; i < dir_path.size(); i = j) {
    std::string dir_name = "";
    for (; j < dir_path.size() && dir_path[j] != '/'; ++j) {
      dir_name += dir_path[j];
    }
    for(; j < dir_path.size() && dir_path[j] == '/'; ++j);
    if (j == dir_path.size()) {
      info.path = std::move(dir_name);
      break;
    }
    InodeRawPtr inode = nullptr;
    int r = ceph_ll_lookup(mnt, info.parent->inode.get(), dir_name.c_str(),
                           &inode, &stx, 0, sync_flags, perms);
    if (r < 0) {
      // parent and path must fit together, also after an error
      info.path = dir_path.substr(i);
      return r;
    }
    if (!turn_off_assert) {
      ceph_assert(inode != nullptr);
    }
    info.parent = std::make_shared<AncestorsLink>(
        std::move(info.parent), std::move(create_inode_shared_ptr(mnt, inode)));
  }
  info.gap = false;
  return 0;
}

int PeerReplayer::ll_open_inode(MountRef mnt,
                                FHandles::LL_Fhandle_Info::InodeInfo &info,
                                struct ceph_statx &stx, unsigned int want,
                                UserPermRef perms) {
  int r = ll_reduce_gap(mnt, info, perms);
  if (r < 0) {
    info.inode = nullptr;
    if (r == -ENOENT || r == -ENOTDIR) {
      // a directory above it does not exist there
      dout(10) << ": no " << info.path << dendl;
    } else {
      derr << ": failed to reduce gap for " << info.path << ": "
           << cpp_strerror(r) << dendl;
    }
    return r;
  }
  r = ll_open_inode(mnt, info.parent->inode, info.path, info.inode, stx, want,
                    perms);
  if (r < 0) {
    return r;
  }
  return 0;
}

int PeerReplayer::ll_open_dirp(MountRef mnt, InodeSharedPtr &inode,
                               DirUniquePtr &udirp, UserPermRef perms) {
  DirRawPtr rdirp = nullptr;
  int r = ceph_ll_opendir(mnt, inode.get(), &rdirp, perms);
  if (r < 0) {
    rdirp = nullptr;
    udirp = nullptr;
    return r;
  }
  if (!turn_off_assert) {
    ceph_assert(rdirp != nullptr);
  }
  udirp = create_dirp_unique_ptr(mnt, rdirp);
  return 0;
}

int PeerReplayer::open_dir(MountRef mnt, const std::string &dir_path,
                           boost::optional<uint64_t> snap_id) {
  dout(20) << ": dir_path=" << dir_path << dendl;
  if (snap_id) {
    dout(20) << ": expected snapshot id=" << *snap_id << dendl;
  }

  int fd = ceph_open(mnt, dir_path.c_str(), O_DIRECTORY | O_RDONLY, 0);
  if (fd < 0) {
    derr << ": cannot open dir_path=" << dir_path << ": " << cpp_strerror(fd)
         << dendl;
    return fd;
  }

  if (!snap_id) {
    return fd;
  }

  snap_info info;
  int r = ceph_get_snap_info(mnt, dir_path.c_str(), &info);
  if (r < 0) {
    derr << ": failed to fetch snap_info for path=" << dir_path
         << ": " << cpp_strerror(r) << dendl;
    ceph_close(mnt, fd);
    return r;
  }

  if (info.id != *snap_id) {
    dout(5) << ": got mismatching snapshot id for path=" << dir_path << " (" << info.id
            << " vs " << *snap_id << ") -- possible recreate" << dendl;
    ceph_close(mnt, fd);
    return -EINVAL;
  }

  return fd;
}

int PeerReplayer::ll_pre_sync_check_and_open_registry_inodes(
    const std::string &dir_root, const Snapshot &current,
    boost::optional<Snapshot> prev, DirRegistry *registry) {
  dout(20) << ": dir_root=" << dir_root << ", current=" << current << dendl;
  if (prev) {
    dout(20) << ": dir_root=" << dir_root << ", prev=" << prev << dendl;
  }
  int r = check_snapshot(dir_root, current);
  if (r < 0) {
    return r;
  }
  std::size_t pos = dir_root.find_first_not_of('/');
  std::string cur_path = (pos == std::string::npos ? "." : dir_root.substr(pos));
  auto cur_snap_path = snapshot_path(m_cct, cur_path, current.first);

  struct ceph_statx stx;
  registry->remotediff_fh.ll_info.c_info.parent =
      std::make_shared<AncestorsLink>(nullptr, m_local_root_inode);
  registry->remotediff_fh.ll_info.c_info.path = cur_snap_path;
  registry->remotediff_fh.ll_info.c_info.inode = nullptr;
  registry->remotediff_fh.ll_info.c_info.gap = true;
  r = ll_open_inode(m_local_mount, registry->remotediff_fh.ll_info.c_info,
                    stx, 0, m_local_perms);

  if (r < 0) {
    derr << ": error occurred while doing low level opening of local inode of "
            "dir="
         << cur_snap_path << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  // the ancestors are: ..., the live directory, .snap
  registry->live_dir = registry->remotediff_fh.ll_info.c_info.parent->link->inode;
  registry->snap_seq = 0;
  registry->snapdiff_fh.ll_info.c_info = registry->remotediff_fh.ll_info.c_info;
  registry->snapdiff_fh.m_current = current;
  registry->remotediff_fh.m_current = current;
  registry->snapdiff_fh.m_prev = prev;

  if (prev) {
    auto prev_snap_path = snapshot_path(m_cct, cur_path, (*prev).first);
    registry->snapdiff_fh.ll_info.p_info.parent =
        std::make_shared<AncestorsLink>(nullptr, m_local_root_inode);
    registry->snapdiff_fh.ll_info.p_info.path = prev_snap_path;
    registry->snapdiff_fh.ll_info.p_info.inode = nullptr;
    registry->snapdiff_fh.ll_info.p_info.gap = true;
    r = check_snapshot(dir_root, *prev);
    if (r == 0) {
      r = ll_open_inode(m_local_mount, registry->snapdiff_fh.ll_info.p_info,
                        stx, 0, m_local_perms);
    }
    if (r < 0) {
      // compare with the remote side then
      derr << ": error occurred while doing low level opening of local inode "
              "of dir="
           << prev_snap_path << " : " << cpp_strerror(r) << dendl;
    }
    registry->snapdiff_fh.p_mnt = m_local_mount;
    registry->snapdiff_fh.ll_info.p_perms = m_local_perms;
  }
  registry->remotediff_fh.ll_info.r_info.parent =
      std::make_shared<AncestorsLink>(nullptr, m_remote_root_inode);
  registry->remotediff_fh.ll_info.r_info.path = cur_path;
  registry->remotediff_fh.ll_info.r_info.inode = nullptr;
  registry->remotediff_fh.ll_info.r_info.gap = true;
  r = ll_open_inode(m_remote_mount, registry->remotediff_fh.ll_info.r_info, stx,
                    0, m_remote_perms);
  if (r < 0) {
    derr << ": error occurred while opening remote low level inode of dir="
         << dir_root << " : " << cpp_strerror(r) << dendl;
    return r;
  }
  registry->remotediff_fh.p_mnt = m_remote_mount;
  registry->snapdiff_fh.ll_info.r_info =
      registry->remotediff_fh.ll_info.p_info =
          registry->remotediff_fh.ll_info.r_info;

  registry->remotediff_fh.ll_info.p_perms = m_remote_perms;

  registry->snapdiff_fh.ll_info.c_info.parent = std::make_shared<AncestorsLink>(
      registry->snapdiff_fh.ll_info.c_info.parent,
      registry->snapdiff_fh.ll_info.c_info.inode);
  registry->snapdiff_fh.ll_info.c_info.path = "";
  registry->snapdiff_fh.ll_info.c_info.gap = false;

  registry->snapdiff_fh.ll_info.p_info.parent = std::make_shared<AncestorsLink>(
      registry->snapdiff_fh.ll_info.p_info.parent,
      registry->snapdiff_fh.ll_info.p_info.inode);
  registry->snapdiff_fh.ll_info.p_info.path = "";
  registry->snapdiff_fh.ll_info.p_info.gap = false;

  registry->snapdiff_fh.ll_info.r_info.parent = std::make_shared<AncestorsLink>(
      registry->snapdiff_fh.ll_info.r_info.parent,
      registry->snapdiff_fh.ll_info.r_info.inode);
  registry->snapdiff_fh.ll_info.r_info.path = "";
  registry->snapdiff_fh.ll_info.r_info.gap = false;

  registry->remotediff_fh.ll_info.c_info.parent =
      std::make_shared<AncestorsLink>(
          registry->remotediff_fh.ll_info.c_info.parent,
          registry->remotediff_fh.ll_info.c_info.inode);
  registry->remotediff_fh.ll_info.c_info.path = "";
  registry->remotediff_fh.ll_info.c_info.gap = false;

  registry->remotediff_fh.ll_info.p_info.parent =
      std::make_shared<AncestorsLink>(
          registry->remotediff_fh.ll_info.p_info.parent,
          registry->remotediff_fh.ll_info.p_info.inode);
  registry->remotediff_fh.ll_info.p_info.path = "";
  registry->remotediff_fh.ll_info.p_info.gap = false;

  registry->remotediff_fh.ll_info.r_info.parent =
      std::make_shared<AncestorsLink>(
          registry->remotediff_fh.ll_info.r_info.parent,
          registry->remotediff_fh.ll_info.r_info.inode);
  registry->remotediff_fh.ll_info.r_info.path = "";
  registry->remotediff_fh.ll_info.r_info.gap = false;

  if (registry->snapdiff_fh.ll_info.p_info.inode == nullptr) {
    r = ll_open_common_snapshot(dir_root, cur_path, current, registry);
    if (r < 0) {
      return r;
    }
  }
  registry->birth_times = get_birth_times(dir_root, registry->remote_snap);
  return 0;
}

// The remote side is the diff base if nobody knows exactly what is there: after some
// failures, or if a snapshot that was copied in part does not exist any more.  Then
// files are compared by size and mtime.  The newest snapshot that both sides have
// tells which of them have been replaced by others since then, see
// SyncMechanism::ll_may_be_replaced_file().  Without it, the sync works like rsync.
int PeerReplayer::ll_open_common_snapshot(const std::string &dir_root,
                                          const std::string &cur_path,
                                          const Snapshot &current,
                                          DirRegistry *registry) {
  std::map<uint64_t, std::string> local_snaps, remote_snaps;
  int r = build_snap_map(dir_root, &local_snaps);
  if (r == 0) {
    r = build_snap_map(dir_root, &remote_snaps, true);
  }
  if (r < 0) {
    return r;
  }
  for (auto it = remote_snaps.rbegin(); it != remote_snaps.rend(); ++it) {
    auto local = local_snaps.find(it->first);
    if (local == local_snaps.end() || it->first >= current.second) {
      continue;
    }
    FHandles::LL_Fhandle_Info::InodeInfo info;
    info.parent = std::make_shared<AncestorsLink>(nullptr, m_local_root_inode);
    info.path = snapshot_path(m_cct, cur_path, local->second);
    info.gap = true;
    struct ceph_statx stx;
    char btime[64] = {0};
    r = ll_open_inode(m_local_mount, info, stx, 0, m_local_perms);
    if (r == 0) {
      r = ceph_ll_getxattr(m_local_mount, info.inode.get(), "ceph.snap.btime",
                           btime, sizeof(btime) - 1, m_local_perms);
    }
    if (r == -ENOENT) {
      continue; // it has been deleted just now
    }
    if (r < 0) {
      derr << ": failed to open snapshot=" << local->second << " of dir_root="
           << dir_root << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    info.parent = std::make_shared<AncestorsLink>(info.parent, info.inode);
    info.path = "";
    info.gap = false;
    registry->common_info = info;
    registry->common_snap = {local->second, local->first};
    // the clocks of the clients can differ
    registry->common_time = strtoll(btime, nullptr, 10) - 3600;
    dout(5) << ": dir_root=" << dir_root << ", newest common snapshot="
            << local->second << ", taken at " << btime << dendl;
    return 0;
  }
  return 0;
}

int PeerReplayer::pre_sync_check_and_open_handles(
    const std::string &dir_root,
    const Snapshot &current, boost::optional<Snapshot> prev,
    FHandles *snapdiff_fh, FHandles* remotediff_fh) {
  dout(20) << ": dir_root=" << dir_root << ", current=" << current << dendl;
  if (prev) {
    dout(20) << ": dir_root=" << dir_root << ", prev=" << prev << dendl;
  }

  auto cur_snap_path = snapshot_path(m_cct, dir_root, current.first);
  auto fd = open_dir(m_local_mount, cur_snap_path, current.second);
  if (fd < 0) {
    return fd;
  }
  snapdiff_fh->c_fd = snapdiff_fh->p_fd = remotediff_fh->c_fd =
      remotediff_fh->p_fd = -1;

  // current snapshot file descriptor
  snapdiff_fh->m_current = current;
  snapdiff_fh->m_prev = prev;
  snapdiff_fh->c_fd = fd;
  remotediff_fh->c_fd = fd;

  if (prev) {
    auto prev_snap_path = snapshot_path(m_cct, dir_root, (*prev).first);
    snapdiff_fh->p_fd = open_dir(m_local_mount, prev_snap_path, (*prev).second);
    snapdiff_fh->p_mnt = m_local_mount;
  }
  remotediff_fh->p_fd = open_dir(m_remote_mount, dir_root, boost::none);
  remotediff_fh->p_mnt = m_remote_mount;

  if (remotediff_fh->p_fd < 0) {
    ceph_close(m_local_mount, remotediff_fh->c_fd);
    if (snapdiff_fh->p_fd >= 0) {
      ceph_close(m_local_mount, snapdiff_fh->p_fd);
    }
    return remotediff_fh->p_fd;
  }

  {
    std::scoped_lock locker(m_lock);
    auto it = m_registered.find(dir_root);
    ceph_assert(it != m_registered.end());
    snapdiff_fh->r_fd_dir_root = it->second->fd;
    remotediff_fh->r_fd_dir_root = it->second->fd;
  }

  dout(0) << ": using "
          << ((snapdiff_fh->p_fd >= 0)
                  ? ("local (previous) snapshot " + (*prev).first)
                  : "remote dir_root")
          << " for incremental transfer" << dendl;
  return 0;
}

// sync the mode of the remote dir_root with that of the local dir_root
int PeerReplayer::sync_perms(const std::string& path) {
  int r = 0;
  struct ceph_statx tstx;

  // This is the live directory, so the client must have a look (no DONT_SYNC).
  r = ceph_statx(m_local_mount, path.c_str(), &tstx, CEPH_STATX_MODE,
		 AT_SYMLINK_NOFOLLOW);
  if (r < 0) {
    derr << ": failed to fetch stat for local path: "
	 << cpp_strerror(r) << dendl;
    return r;
  }
  struct ceph_statx rstx;
  r = ceph_statx(m_remote_mount, path.c_str(), &rstx, CEPH_STATX_MODE,
		 AT_SYMLINK_NOFOLLOW);
  if (r == 0 && rstx.stx_mode == tstx.stx_mode) {
    return 0;
  }
  r = ceph_chmod(m_remote_mount, path.c_str(), tstx.stx_mode & ~S_IFMT);
  if (r < 0) {
    derr << ": failed to set mode for remote path: "
	 << cpp_strerror(r) << dendl;
    return r;
  }
  return 0;
}

void PeerReplayer::DirSyncPool::start_scanner() {
  auto dir_scanner = new DirScanner();
  dir_scanner->stop_called = false;
  dir_scanner->active = true;
  dir_scanner->worker = std::thread(&DirSyncPool::run, this, dir_scanner);
  dir_scanners.push_back(dir_scanner);
}

void PeerReplayer::DirSyncPool::start_deleter() {
  auto deleter = new DirScanner();
  deleter->deleter = true;
  deleter->stop_called = false;
  deleter->active = true;
  deleter->worker = std::thread(&DirSyncPool::run, this, deleter);
  deleters.push_back(deleter);
}

void PeerReplayer::DirSyncPool::activate() {
  std::scoped_lock lock(mtx);
  active = true;
  for (int i = 0; i < num_threads; ++i) {
    start_scanner();
  }
}

void PeerReplayer::DirSyncPool::drain_queue() {
  {
    std::scoped_lock lock(mtx);
    while (!sync_queue.empty()) {
      auto &task = sync_queue.front();
      task->complete(-1);
      sync_queue.pop();
      queued--;
    }
    while (!delete_queue.empty()) {
      auto &task = delete_queue.front();
      task->complete(-1);
      delete_queue.pop();
      queued_deletes--;
    }
  }
  pick_cv.notify_all();
  delete_cv.notify_all();
}

// This can wait for room in the queue of the file pool, so do not hold the lock.
void PeerReplayer::DirSyncPool::hand_over_batch(
    DirScanner *dir_scanner, std::unique_lock<std::mutex> &lock) {
  if (dir_scanner->local_batch.empty()) {
    return;
  }
  std::queue<FileSyncMechanism *> batch;
  std::swap(batch, dir_scanner->local_batch);
  ++handing_over;
  lock.unlock();
  replayer->file_mirror_pool.sync_file_data(&batch,
                                            registry->get_file_sync_queue_idx());
  lock.lock();
  if (--handing_over == 0) {
    hand_over_cv.notify_all();
  }
}

// The scan is done.  After this, the file pool has all files.
void PeerReplayer::DirSyncPool::sync_finish() {
  std::unique_lock<std::mutex> lock(mtx);
  active = false; // so dir_scanners and deleters do not change any more
  for (auto &dir_scanner : dir_scanners) {
    hand_over_batch(dir_scanner, lock);
  }
  for (auto &deleter : deleters) {
    hand_over_batch(deleter, lock);
  }
  hand_over_cv.wait(lock, [this] { return handing_over == 0; });

  lock.unlock();
  pick_cv.notify_all();
}

void PeerReplayer::DirSyncPool::deactivate() {
  std::unique_lock<std::mutex> lock(mtx);
  active = false;
  // from now on they are all the same
  dir_scanners.insert(dir_scanners.end(), deleters.begin(), deleters.end());
  deleters.clear();
  for (auto& dir_scanner : dir_scanners) {
    dir_scanner->stop_called = true;
  }

  lock.unlock();
  drain_queue();

  for (auto& dir_scanner : dir_scanners) {
    dir_scanner->join();
  }

  lock.lock();

  for (int i = 0; i < dir_scanners.size(); ++i) {
    if (dir_scanners[i]) {
      delete dir_scanners[i];
      dir_scanners[i] = nullptr;
    }
  }
  dir_scanners.clear();
}

void PeerReplayer::DirSyncPool::run(DirScanner *dir_scanner) {
  const bool deleter = dir_scanner->deleter;
  auto &queue = deleter ? delete_queue : sync_queue;
  auto &cv = deleter ? delete_cv : pick_cv;
  while (true) {
    SyncMechanism *task;
    {
      std::unique_lock<std::mutex> lock(mtx);
      if (queue.empty() || dir_scanner->stop_called) {
        // nothing to scan for now, do not keep the files until it is all done
        hand_over_batch(dir_scanner, lock);
      }
      idle_deleters += deleter;
      cv.wait(lock, [&queue, &dir_scanner] {
        return (dir_scanner->stop_called || !queue.empty());
      });
      idle_deleters -= deleter;
      if (dir_scanner->stop_called) {
        // there may be fewer threads now, but the sync goes on
        dir_scanner->active = false;
        dir_scanner->local_stat.flush(sync_stat->current_stat);
        break;
      }
      task = queue.front();
      task->local_stat = &dir_scanner->local_stat;
      task->local_batch = &dir_scanner->local_batch;
      queue.pop();
      (deleter ? queued_deletes : queued)--;
    }
    task->complete(low_level);
  }
}

bool PeerReplayer::DirSyncPool::_try_sync(SyncMechanism *task) {
  {
    std::unique_lock<std::mutex> lock(mtx);
    if ((int)sync_queue.size() >= qlimit) {
      return false;
    }
    task->sync_in_flight();
    sync_queue.emplace(task);
    queued++;
  }
  pick_cv.notify_one();
  return true;
}

bool PeerReplayer::DirSyncPool::try_sync(SyncMechanism *task) {
  // queued is only a hint here, _try_sync() looks again with the lock
  return queued < qlimit && _try_sync(task);
}

void PeerReplayer::DirSyncPool::sync_anyway(
    SyncMechanism *task, LocalSyncStat *local_stat,
    std::queue<FileSyncMechanism *> *local_batch) {
  if (!try_sync(task)) {
    sync_direct(task, local_stat, local_batch);
  }
}

bool PeerReplayer::DirSyncPool::try_delete(SyncMechanism *task) {
  if (queued_deletes >= qlimit) {
    return false; // only a hint without the lock, but that is enough
  }
  {
    std::scoped_lock lock(mtx);
    if (!active) {
      return false;
    }
    task->sync_in_flight();
    delete_queue.emplace(task);
    queued_deletes++;
    if (idle_deleters < (int)delete_queue.size() &&
        (int)deleters.size() < max_deleters) {
      start_deleter();
    }
  }
  delete_cv.notify_one();
  return true;
}

void PeerReplayer::DirSyncPool::delete_anyway(
    SyncMechanism *task, LocalSyncStat *local_stat,
    std::queue<FileSyncMechanism *> *local_batch) {
  if (!try_delete(task)) {
    sync_direct(task, local_stat, local_batch);
  }
}

void PeerReplayer::DirSyncPool::sync_direct(
    SyncMechanism *task, LocalSyncStat *local_stat,
    std::queue<FileSyncMechanism *> *local_batch) {
  task->sync_in_flight();
  task->local_stat = local_stat;
  task->local_batch = local_batch;
  task->complete(low_level);
}

void PeerReplayer::DirSyncPool::update_state(int thread_count) {
  std::vector<DirScanner *> finished;
  {
    std::scoped_lock lock(mtx);
    if (!active || thread_count == num_threads) {
      return;
    }
    dout(0) << ": updating number of threads in directory scanner threadpool "
               "for directory="
            << epath << " from " << num_threads << " to " << thread_count
            << dendl;
    // A thread that has to stop finishes its task first.  Until then it stays at
    // the end of the list, and works on if it is needed again.
    while (num_threads > thread_count) {
      dir_scanners[--num_threads]->stop_called = true;
    }
    for (auto it = dir_scanners.begin() + num_threads;
         it != dir_scanners.end();) {
      if ((*it)->active) {
        ++it;
      } else {
        finished.push_back(*it);
        it = dir_scanners.erase(it);
      }
    }
    while (num_threads < thread_count) {
      if (num_threads == (int)dir_scanners.size()) {
        start_scanner();
      } else {
        dir_scanners[num_threads]->stop_called = false;
      }
      ++num_threads;
    }
  }
  pick_cv.notify_all();
  for (auto &dir_scanner : finished) {
    dir_scanner->join();
    delete dir_scanner;
  }
}

// If there are more now, the others go on until the end of this sync.
void PeerReplayer::DirSyncPool::update_max_deleters(int _max_deleters) {
  std::scoped_lock lock(mtx);
  max_deleters = _max_deleters;
}

void PeerReplayer::DirSyncPool::update_qlimit(int _qlimit) {
  std::unique_lock<std::mutex> lock(mtx);
  qlimit = _qlimit;
}

bool SyncMechanism::ll_populate_remote_inode_with_diff_base() { // need to be
                                                                // checked
  if (fh.p_mnt == replayer->m_remote_mount &&
      cur_entry->fh.ll_info.r_info.inode == nullptr &&
      cur_entry->fh.ll_info.p_info.inode != nullptr &&
      !cur_entry->fh.ll_info.p_info.gap) {
    if (!replayer->turn_off_assert) {
      ceph_assert(cur_entry->fh.ll_info.p_info.parent != nullptr);
      ceph_assert(cur_entry->fh.ll_info.p_info.parent->inode != nullptr);
    }
    cur_entry->fh.ll_info.r_info = cur_entry->fh.ll_info.p_info;
    return true;
  }
  return false;
}

// If this asks for the file, @rstx gets the birth time and the ctime, or else a mask of 0.
int SyncMechanism::ll_populate_remote_inode(struct ceph_statx *rstx) {
  int r = 0;
  if (rstx) {
    rstx->stx_mask = 0;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.r_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.r_info.parent->inode != nullptr);
  }
  if (cur_entry->fh.ll_info.r_info.inode != nullptr) {
    if (!replayer->turn_off_assert) {
      ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
    }
    return 0;
  }
  if (!ll_populate_remote_inode_with_diff_base()) {
    struct ceph_statx stx;
    r = replayer->ll_open_inode(replayer->m_remote_mount,
                                cur_entry->fh.ll_info.r_info, rstx ? *rstx : stx,
                                rstx ? CEPH_STATX_BTIME | CEPH_STATX_CTIME : 0,
                                replayer->m_remote_perms);
    if (r < 0) {
      return r;
    }
  }
  return 0;
}

int SyncMechanism::ll_update_remote_stat(bool copied) {
  int mask = 0, r = 0;
  struct ceph_statx cstx = cur_entry->stx;
  struct ceph_statx& pstx = cur_entry->pstx;

  if (!cur_entry->create_fresh() && !cur_entry->purge_remote()) {
    if ((cstx.stx_mode & ~S_IFMT) != (pstx.stx_mode & ~S_IFMT)) {
      mask = mask | CEPH_SETATTR_MODE;
    }
    // if (cstx.stx_size != pstx.stx_size && !S_ISDIR(cstx.stx_mode)) {
    //   mask = mask | CEPH_SETATTR_SIZE;
    // }
    if (cstx.stx_uid != pstx.stx_uid) {
      mask = mask | CEPH_SETATTR_UID;
    }
    if (cstx.stx_gid != pstx.stx_gid) {
      mask = mask | CEPH_SETATTR_GID;
    }
    if (cstx.stx_mtime != pstx.stx_mtime && !S_ISDIR(cstx.stx_mode)) {
      mask = mask | CEPH_SETATTR_MTIME;
    }
  } else {
    mask = CEPH_SETATTR_MODE | CEPH_SETATTR_UID | CEPH_SETATTR_GID;
    if (!S_ISDIR(cstx.stx_mode)) {
      // mask |= (CEPH_SETATTR_MTIME | CEPH_SETATTR_SIZE);
      mask |= (CEPH_SETATTR_MTIME);
    }
  }
  if (copied) {
    // writing has changed the mtime, also if it is the same in both snapshots
    mask |= CEPH_SETATTR_MTIME;
  }
  if (mask & (CEPH_SETATTR_UID | CEPH_SETATTR_GID)) {
    // a new owner clears suid and sgid
    mask |= CEPH_SETATTR_MODE;
  }
  if (S_ISDIR(cstx.stx_mode)) {
    local_stat->inc_dir_scanned_count(sync_stat->current_stat,
                                      replayer->stat_flush_counter_gap);
  }
  if (mask == 0) {
    if (!S_ISDIR(cstx.stx_mode)) {
      local_stat->inc_files_skipped_count(sync_stat->current_stat,
                                          replayer->stat_flush_counter_gap);
    }
    return 0;
  }

  struct ceph_statx rstx;
  r = ll_populate_remote_inode(&rstx);
  if (r < 0) {
    derr << ": failed to populate low level inode of remote cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (!S_ISDIR(cstx.stx_mode) && (cstx.stx_mask & CEPH_STATX_BTIME)) {
    // It tells which file this is a copy of, see ll_may_be_replaced_file().  If only
    // the attributes change, that is known if the copy is not older than the source.
    // An older one can be what an old version of the mirror has missed, but not if it
    // was there before the first copy.
    if (fh.p_mnt == replayer->m_remote_mount) {
      rstx = pstx;
    }
    const auto &birth_times = registry->birth_times;
    if (copied || cur_entry->create_fresh() ||
        ((rstx.stx_mask & CEPH_STATX_BTIME) &&
         (!(rstx.stx_btime < cstx.stx_btime) ||
          (birth_times.seeded && !birth_times.is_ours(rstx))))) {
      mask |= CEPH_SETATTR_BTIME;
    }
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.r_info.inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.r_info.gap);
  }
  r = ceph_ll_setattr(replayer->m_remote_mount,
                      cur_entry->fh.ll_info.r_info.inode.get(), &cstx, mask,
                      replayer->m_remote_perms);

  if (r < 0) {
    derr << ": failed to do low level set attribute for remote cur entry="
         << abs_path(registry->dir_root, cur_entry->epath) << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  if (!S_ISDIR(cur_entry->stx.stx_mode)) {
    local_stat->inc_files_attr_synced_count(sync_stat->current_stat,
                                            replayer->stat_flush_counter_gap);
  } else {
    local_stat->inc_dir_attr_synced_count(sync_stat->current_stat,
                                          replayer->stat_flush_counter_gap);
  }
  // dout(0) << ": --->" << cur_entry->epath << dendl;
  return 0;
}

int SyncMechanism::ll_populate_cur_stat_and_cur_inode() {
  // dout(0) << ": 1--->" << cur_entry->epath << dendl;
  int r = 0;
  int mask = ll_cur_stat_mask();
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.c_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.c_info.parent->inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.c_info.gap);
  }
  if (cur_entry->fh.ll_info.c_info.inode == nullptr) {
    r = replayer->ll_open_inode(
        replayer->m_local_mount, cur_entry->fh.ll_info.c_info, cur_entry->stx,
        (cur_entry->stat_known ? 0 : mask), replayer->m_local_perms);
    if (r < 0) {
      derr << ": failed to do low level opening of cur snapshot's cur entry= "
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  } else if (!cur_entry->stat_known) {
    r = ceph_ll_getattr(
        replayer->m_local_mount, cur_entry->fh.ll_info.c_info.inode.get(),
        &cur_entry->stx, mask, replayer->sync_flags, replayer->m_local_perms);
    if (r < 0) {
      derr << ": failed to gather low level stat of cur snapshot's cur entry= "
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  }
  cur_entry->stat_known = true;
  // dout(0) << ": 2--->" << cur_entry->epath << dendl;
  return 0;
}

int SyncMechanism::populate_current_stat(const PeerReplayer::FHandles &fh) {
  int r = 0;
  if (!cur_entry->stat_known) { // stat populated
    r = ceph_statxat(m_local, fh.c_fd, cur_entry->epath.c_str(),
                     &cur_entry->stx,
                     CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                         CEPH_STATX_SIZE | CEPH_STATX_ATIME | CEPH_STATX_MTIME,
                     replayer->sync_flags);
    if (r < 0) {
      derr << ": failed to stat cur entry= " << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      derr << ": failed to stat cur entry= " << cur_entry->epath << ", "
           << cur_entry->sync_is_snapdiff() << dendl;
      return r;
    }
    cur_entry->set_stat_known();
  }

  return r;
}

int SyncMechanism::ll_populate_prev_stat_and_prev_inode() {
  int r = 0;
  bool purge_remote = cur_entry->purge_remote();
  bool create_fresh = cur_entry->create_fresh();
  int mask = ll_prev_stat_mask();
  // dout(0) << ": 1--->" << cur_entry->epath << ", purge_remote=" << purge_remote
  //         << ", create_fresh=" << create_fresh << dendl;

  if (create_fresh || (purge_remote && cur_entry->prev_d_type != -1)) {
    return 0;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.p_info.parent != nullptr);
    ceph_assert(cur_entry->fh.ll_info.p_info.parent->inode != nullptr);
  }
  if (cur_entry->fh.ll_info.p_info.inode == nullptr) {
    r = replayer->ll_open_inode(
        fh.p_mnt, cur_entry->fh.ll_info.p_info, cur_entry->pstx,
        (cur_entry->pstat_known ? 0 : mask), fh.ll_info.p_perms);
    if (!replayer->turn_off_assert && r == 0) {
      ceph_assert(!cur_entry->fh.ll_info.p_info.gap);
    }
    if (r < 0 && r != -ENOENT) {
      derr << ": failed to do low level openning of diff base's cur entry= "
           << (fh.p_mnt == replayer->m_local_mount
                   ? abs_path(registry->dir_root, cur_entry->epath,
                              (*fh.m_prev).first, replayer->m_cct)
                   : abs_path(registry->dir_root, cur_entry->epath))
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  } else if (!cur_entry->pstat_known) {
    if (!replayer->turn_off_assert) {
      ceph_assert(!cur_entry->fh.ll_info.p_info.gap);
    }
    r = ceph_ll_getattr(fh.p_mnt, cur_entry->fh.ll_info.p_info.inode.get(),
                        &cur_entry->pstx, mask,
                        replayer->get_sync_flags(fh.p_mnt),
                        fh.ll_info.p_perms);
    if (r < 0 && r != -ENOENT) {
      derr << ": failed to gather low level stat of diff base's cur entry= "
           << (fh.p_mnt == replayer->m_local_mount
                   ? abs_path(registry->dir_root, cur_entry->epath,
                              (*fh.m_prev).first, replayer->m_cct)
                   : abs_path(registry->dir_root, cur_entry->epath))
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  }
  purge_remote = (r == 0 && (cur_entry->stx.stx_mode & S_IFMT) !=
                                (cur_entry->pstx.stx_mode & S_IFMT));
  create_fresh = (r == -ENOENT);
  if (purge_remote) {
    cur_entry->change_mask |= PeerReplayer::SyncEntry::PURGE_REMOTE;
  }
  if (create_fresh) {
    cur_entry->change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
  }

  cur_entry->prev_d_type =
      ((r == -ENOENT) ? -1
                      : ((!S_ISDIR(cur_entry->pstx.stx_mode)) ? (int)DT_REG
                                                              : (int)DT_DIR));
  cur_entry->pstat_known = true;
  // dout(0) << ": 2--->" << cur_entry->epath << ", purge_remote=" << purge_remote
  //         << ", create_fresh=" << create_fresh << dendl;
  return 0;
}

int SyncMechanism::populate_change_mask(const PeerReplayer::FHandles &fh) {
  int r = 0;
  bool purge_remote = cur_entry->purge_remote();
  bool create_fresh = cur_entry->create_fresh();
  struct ceph_statx pstx;
  if (cur_entry->change_mask_populated()) {
    return 0;
  }
  if (!create_fresh && !purge_remote) {
    int pstat_r =
        ceph_statxat(fh.p_mnt, fh.p_fd, cur_entry->epath.c_str(), &pstx,
                     CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                         CEPH_STATX_SIZE | CEPH_STATX_ATIME | CEPH_STATX_MTIME,
                     replayer->sync_flags);
    if (pstat_r < 0 && pstat_r != -ENOENT && pstat_r != -ENOTDIR) {
      r = pstat_r;
      derr << ": failed to stat prev entry= " << cur_entry->epath << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    purge_remote = pstat_r == 0 && ((cur_entry->stx.stx_mode & S_IFMT) !=
                                    (pstx.stx_mode & S_IFMT));
    create_fresh = (pstat_r < 0);
  }
  replayer->build_change_mask(pstx, cur_entry->stx, create_fresh, purge_remote,
                              cur_entry->change_mask);
  return 0;
}

void LL_DeleteMechanism::finish(int r) {
  if (r >= 0) {
    bool pending = false;
    r = delete_entry(&pending);
    if (r < 0) {
      registry->set_failed(r);
    }
    if (!pending) {
      if (r == 0) {
        run_next(then);
      } else if (parent) {
        parent->failed = true;
      }
      put_node(parent);
    }
  } else {
    registry->set_failed(-ECANCELED); // dropped
  }
  registry->dec_sync_indicator();
}

void DeleteMechanism::finish(int r) {
  if (r < 0) {
    registry->set_failed(-ECANCELED); // dropped
    goto notify_finish;
  }
  r = replayer->cleanup_remote_entry(cur_entry->epath, registry, fh, sync_stat,
                                     local_stat, not_dir);
  if (r < 0 && r != -ENOENT) {
    derr << ": failed to cleanup remote entry=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    registry->set_failed(r);
  }
notify_finish:
  registry->dec_sync_indicator();
}

void FileSyncMechanism::finish(int r) {
  int x = 0;
  if (r < 0) {
    // dropped: the snapshot must not count as synced
    registry->set_failed(-ECANCELED);
    return;
  }
  x = ((r == 0) ? sync_file() : ll_sync_file());
  if (x < 0) {
    registry->set_failed(x);
  }
}

int FileSyncMechanism::ll_sync_file() {
  int r = ll_copy_to_remote();
  if (r < 0) {
    // derr << ": failed to copy cur entry="
    //      << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
    //                  replayer->m_cct)
    //      << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  return 0;
}

int FileSyncMechanism::sync_file() {
  dout(20) << ": epath=" << cur_entry->epath << dendl;
  int r = replayer->copy_to_remote(cur_entry, registry, fh, file_worker);
  if (r < 0) {
    derr << ": failed to copy path=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  r = replayer->sync_attributes(cur_entry, fh);
  local_stat->inc_files_attr_synced_count(sync_stat->current_stat,
                                          replayer->stat_flush_counter_gap);
  return r;
}

void PeerReplayer::build_change_mask(const struct ceph_statx &pstx,
                                     const struct ceph_statx &cstx,
                                     bool create_fresh, bool purge_remote,
                                     unsigned int &change_mask) {
  change_mask |= SyncEntry::CHANGE_MASK_POPULATED;
  if (!S_ISDIR(pstx.stx_mode)) {
    change_mask |= SyncEntry::WASNT_DIR_IN_PREV_SNAPSHOT;
  }
  if (create_fresh || purge_remote) {
    change_mask |= (CEPH_STATX_MODE | CEPH_STATX_SIZE | CEPH_STATX_UID |
                    CEPH_STATX_GID | CEPH_STATX_MTIME);
    if (create_fresh) {
      change_mask |= SyncEntry::CREATE_FRESH;
    }
    if (purge_remote) {
      change_mask |= SyncEntry::PURGE_REMOTE;
    }
    return;
  }

  if ((cstx.stx_mode & ~S_IFMT) != (pstx.stx_mode & ~S_IFMT)) {
    change_mask = change_mask | CEPH_STATX_MODE;
  }
  if (cstx.stx_size != pstx.stx_size) {
    change_mask = change_mask | CEPH_STATX_SIZE;
  }
  if (cstx.stx_uid != pstx.stx_uid) {
    change_mask = change_mask | CEPH_STATX_UID;
  }
  if (cstx.stx_gid != pstx.stx_gid) {
    change_mask = change_mask | CEPH_STATX_GID;
  }
  if (cstx.stx_mtime != pstx.stx_mtime) {
    change_mask = change_mask | CEPH_STATX_MTIME;
  }
}

void DirSyncMechanism::finish(int r) {
  int x = 0;
  if (r < 0) {
    registry->set_failed(-ECANCELED); // dropped
    goto notify_finish;
  }
  x = ((r == 0) ? sync_tree() : ll_sync_tree());
  if (x < 0) {
    registry->set_failed(x);
  }
notify_finish:
  registry->dec_sync_indicator();
}

int DirSyncMechanism::ll_sync_tree() {
  int r = 0, r1 = 0;
  while (cur_entry && !replayer->should_backoff(registry, &r)) {
    if (cur_entry->needs_remote_sync()) {
      // **--> sync remote
      r = ll_sync_current_entry();
      if (r < 0) {
        r1 = r;
      }
      if (!replayer->skip_error && r < 0) {
        break;
      }
    }
    cur_entry = nullptr;
    r = ll_go_next();
    if (r < 0) {
      r1 = r;
      break;
    }
  }
  return r1;
}

int DirSyncMechanism::sync_tree() {

  int r = 0, r1 = 0;
  while (cur_entry && !replayer->should_backoff(registry, &r)) {
    if (cur_entry->needs_remote_sync()) {
      // **--> sync remote
      r = sync_current_entry();
      if (r < 0) {
        r1 = r;
      }
      if (!replayer->skip_error && r < 0) {
        break;
      }
    }
    r = go_next();
    if (r < 0) {
      r1 = r;
      break;
    }
  }
finish:
  finish_sync();
  return r1;
}

bool DirSyncMechanism::try_spawning(SyncMechanism *syncm) {
  if (registry->sync_pool->try_sync(syncm)) {
    cur_entry = nullptr;
    return true;
  }
  cur_entry = std::move(syncm->cur_entry);
  delete syncm;
  return false;
}

void PeerReplayer::SyncEntry::rollout(FHandles &parent_fh,
                                      const std::string &ename,
                                      PeerReplayer *replayer) {
  if (!replayer->turn_off_assert) {
    ceph_assert(parent_fh.ll_info.c_info.parent != nullptr);
    ceph_assert(parent_fh.ll_info.c_info.parent->inode != nullptr);
    ceph_assert(parent_fh.ll_info.p_info.parent != nullptr);
    ceph_assert(parent_fh.ll_info.p_info.parent->inode != nullptr);
    ceph_assert(parent_fh.ll_info.r_info.parent != nullptr);
    ceph_assert(parent_fh.ll_info.r_info.parent->inode != nullptr);
  }
  fh.ll_info.c_info.inode = nullptr;
  fh.ll_info.p_info.inode = nullptr;
  fh.ll_info.r_info.inode = nullptr;
  if (parent_fh.ll_info.c_info.inode != nullptr) {
    if (!replayer->turn_off_assert) {
      ceph_assert(!parent_fh.ll_info.c_info.gap);
    }
    fh.ll_info.c_info.parent = std::make_shared<AncestorsLink>(
        parent_fh.ll_info.c_info.parent, parent_fh.ll_info.c_info.inode);
    fh.ll_info.c_info.gap = false;
    fh.ll_info.c_info.path = ename;
  } else {
    fh.ll_info.c_info.parent = parent_fh.ll_info.c_info.parent;
    fh.ll_info.c_info.gap = true;
    fh.ll_info.c_info.path =
        std::move(entry_path(parent_fh.ll_info.c_info.path, ename));
  }
  if (parent_fh.ll_info.p_info.inode != nullptr) {
    if (!replayer->turn_off_assert) {
      ceph_assert(!parent_fh.ll_info.p_info.gap);
    }
    fh.ll_info.p_info.parent = std::make_shared<AncestorsLink>(
        parent_fh.ll_info.p_info.parent, parent_fh.ll_info.p_info.inode);
    fh.ll_info.p_info.gap = false;
    fh.ll_info.p_info.path = ename;
  } else {
    fh.ll_info.p_info.parent = parent_fh.ll_info.p_info.parent;
    fh.ll_info.p_info.gap = true;
    fh.ll_info.p_info.path =
        std::move(entry_path(parent_fh.ll_info.p_info.path, ename));
  }
  if (parent_fh.ll_info.r_info.inode != nullptr) {
    if (!replayer->turn_off_assert) {
      ceph_assert(!parent_fh.ll_info.r_info.gap);
    }
    fh.ll_info.r_info.parent = std::make_shared<AncestorsLink>(
        parent_fh.ll_info.r_info.parent, parent_fh.ll_info.r_info.inode);
    fh.ll_info.r_info.gap = false;
    fh.ll_info.r_info.path = ename;
  } else {
    fh.ll_info.r_info.parent = parent_fh.ll_info.r_info.parent;
    fh.ll_info.r_info.gap = true;
    fh.ll_info.r_info.path =
        std::move(entry_path(parent_fh.ll_info.r_info.path, ename));
  }
}

int DirSnapDiffSync::ll_go_next() {
  ceph_assert(fh.p_mnt == replayer->m_local_mount);
  int r = 0;
  while (!m_sync_stack.empty()) {
    std::shared_ptr<PeerReplayer::SyncEntry> &entry = m_sync_stack.top();
    dout(20) << ": top of stack path=" << entry->epath << dendl;
    std::string e_name;
    int d_status, d_type;
    r = 0;
    if (replayer->should_backoff(registry, &r)) {
      return r;
    }
    if (entry->snapdiff_map.empty()) {
      m_sync_stack.pop();
      continue;
    }
    auto it = entry->snapdiff_map.begin();
    e_name = it->first;
    d_status = it->second.first;
    d_type = it->second.second;
    entry->snapdiff_map.erase(it);
    if (d_status == -1) {
      std::shared_ptr<PeerReplayer::SyncEntry> deleted_entry =
          std::make_shared<PeerReplayer::SyncEntry>(
              std::move(entry_path(entry->epath, e_name)));
      deleted_entry->rollout(entry->fh, e_name, replayer);
      deleted_entry->prev_d_type = d_type;
      SyncMechanism *syncm = new LL_DeleteMechanism(
          replayer->m_local_mount, std::move(deleted_entry), registry,
          sync_stat, fh, replayer);
      registry->sync_pool->delete_anyway(syncm, local_stat, local_batch);
      continue;
    }
    std::shared_ptr<PeerReplayer::SyncEntry> d_entry =
        std::make_shared<PeerReplayer::SyncEntry>(
            std::move(entry_path(entry->epath, e_name)));
    d_entry->rollout(entry->fh, e_name, replayer);
    if (d_status == 0) {
      d_entry->change_mask |= PeerReplayer::SyncEntry::PURGE_REMOTE |
                              PeerReplayer::SyncEntry::REPLACED;
      d_entry->prev_d_type = d_type;
    }
    SyncMechanism *syncm =
        new DirSnapDiffSync(replayer->m_local_mount, std::move(d_entry),
                            registry, sync_stat, fh, replayer);
    if (try_spawning(syncm)) {
      continue;
    }
    r = 0;
    break;
  }
  return 0;
}

int DirSnapDiffSync::go_next() {
  int r = 0;
  while (!m_sync_stack.empty()) {
    std::shared_ptr<PeerReplayer::SyncEntry> &entry = m_sync_stack.top();
    dout(20) << ": top of stack path=" << entry->epath << dendl;
    std::string e_name;
    ceph_snapdiff_entry_t sd_entry;
    while (true) {
      if (replayer->should_backoff(registry, &r)) {
        dout(0) << ": backing off r=" << r << dendl;
        return r;
      }
      r = ceph_readdir_snapdiff(&entry->info, &sd_entry);
      if (r < 0) {
        derr << ": failed to read directory=" << entry->epath << dendl;
        if (replayer->skip_error) {
          registry->set_failed(r);
          r = 0; break;
        }
        return r;
      }
      if (r == 0) {
        break;
      }
      std::string d_name = sd_entry.dir_entry.d_name;
      if (d_name == "." || d_name == "..") {
        continue;
      }
      e_name = d_name;
      break;
    }

    std::string epath = entry_path(entry->epath, e_name);
    if (entry->deleted_sibling_exist &&
        entry->deleted_sibling.snapid == (*fh.m_prev).second) {
      std::string deleted_sibling_d_name =
          entry->deleted_sibling.dir_entry.d_name;
      if (r == 0 || sd_entry.snapid == (*fh.m_prev).second ||
          e_name != deleted_sibling_d_name) {
        // prev sibling is a deleted entry, we need to delete it now.
        std::shared_ptr<PeerReplayer::SyncEntry> deleted_entry =
            std::make_shared<PeerReplayer::SyncEntry>(
                entry_path(entry->epath, deleted_sibling_d_name));
        SyncMechanism *syncm = new DeleteMechanism(
            m_local, std::move(deleted_entry), registry, sync_stat, fh,
            replayer, (DT_DIR != entry->deleted_sibling.dir_entry.d_type));
        registry->sync_pool->sync_anyway(syncm, local_stat, local_batch);
        entry->deleted_sibling_exist = false;
      }
    }

    if (r == 0) {
      dout(10) << ": done for directory=" << entry->epath << dendl;
      if (!(m_sync_stack.size() == 1 && entry->epath == ".")) {
        if (ceph_close_snapdiff(&entry->info) < 0) {
          derr << ": failed to close directory=" << entry->epath << dendl;
        }
      }
      m_sync_stack.pop();
      continue;
    }

    if (sd_entry.snapid == (*fh.m_prev).second) {
      entry->deleted_sibling = sd_entry;
      entry->deleted_sibling_exist = true;
      continue;
    }

    struct ceph_statx cstx;
    cur_entry = std::make_shared<PeerReplayer::SyncEntry>(
        epath, ceph_snapdiff_info(), cstx, 0);
    if (entry->deleted_sibling_exist &&
        entry->deleted_sibling.snapid == (*fh.m_prev).second &&
        sd_entry.snapid == fh.m_current.second &&
        std::string(entry->deleted_sibling.dir_entry.d_name) == e_name) {
      // this is an entry where previous need to be purged
      cur_entry->change_mask |= PeerReplayer::SyncEntry::PURGE_REMOTE;
      entry->deleted_sibling_exist = false;
    }

    SyncMechanism *syncm = new DirSnapDiffSync(
        m_local, std::move(cur_entry), registry, sync_stat, fh, replayer);
    if (try_spawning(syncm)) {
      continue;
    }
    r = 0;
    break;
  }
  return r;
}

int DirSnapDiffSync::ll_sync_current_entry() {
  // dout(0) << ": --->" << cur_entry->epath << dendl;
  ceph_assert(fh.p_mnt == replayer->m_local_mount);
  int r = 0;
  bool failed_prev =
      (sync_stat->synced_snap_count == 0 || sync_stat->nr_failures > 0);

  r = ll_populate_cur_stat_and_cur_inode();
  if (r < 0) {
    derr << ": failed to populate low level stat and inode of cur snapshot's "
            "cur entry="
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }

  r = ll_populate_prev_stat_and_prev_inode();
  if (r < 0) {
    derr << ": failed to populate low level stat and inode of diff base's cur "
            "entry="
         << abs_path(registry->dir_root, cur_entry->epath, (*fh.m_prev).first,
                     replayer->m_cct)
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }

  bool need_data_sync =
      !S_ISDIR(cur_entry->stx.stx_mode) &&
      (cur_entry->create_fresh() || cur_entry->purge_remote() ||
       (cur_entry->stx.stx_mtime != cur_entry->pstx.stx_mtime) ||
       (cur_entry->stx.stx_size != cur_entry->pstx.stx_size));

  if ((S_ISDIR(cur_entry->stx.stx_mode) && cur_entry->create_fresh()) ||
      cur_entry->purge_remote() || (need_data_sync && failed_prev)) {
    SyncMechanism *syncm = nullptr;
    if (failed_prev) {
      cur_entry->fh.ll_info.p_info = cur_entry->fh.ll_info.r_info;
      // we need to re-calculate for remote
      cur_entry->change_mask &= PeerReplayer::SyncEntry::REPLACED;
      cur_entry->pstat_known = false; // we need to re-calculate for remote
      cur_entry->prev_d_type = -1;    // we need to re-calculate for remote
    }
    syncm = new DirBruteDiffSync(
        replayer->m_local_mount, std::move(cur_entry), registry, sync_stat,
        failed_prev ? registry->remotediff_fh : fh, replayer);
    registry->sync_pool->sync_direct(syncm, local_stat, local_batch);
    cur_entry = nullptr;
    return 0;
  }

  // if (fh.p_mnt == replayer->m_local_mount && fh.m_current.first == "snap_9") {
  //   dout(0) << ": --->" << cur_entry->epath
  //          << ", p_inode=" << cur_entry->fh.ll_info.p_info.inode
  //          << ", c_inode=" << cur_entry->fh.ll_info.c_info.inode
  //          << ", r_inode=" << cur_entry->fh.ll_info.r_info.inode
  //          << ", S_ISDIR(cur_entry->stx.stx_mode)=" << S_ISDIR(cur_entry->stx.stx_mode)
  //          << ", create_fresh=" << cur_entry->create_fresh()
  //          << ", purge_remote=" << cur_entry->purge_remote()
  //          << ", cur_entry->stx.stx_mtime=" << cur_entry->stx.stx_mtime
  //          << ", cur_entry->pstx.stx_mtime=" << cur_entry->pstx.stx_mtime
  //          << ", cur_entry->stx.stx_size=" << cur_entry->stx.stx_size
  //          << ", cur_entry->pstx.stx_size=" << cur_entry->pstx.stx_size
  //          << ", need_data_sync=" << need_data_sync
  //          << dendl;
  // }

  if (S_ISDIR(cur_entry->stx.stx_mode)) {
    r = ll_update_remote_stat();
    if (r < 0) {
      derr << ": failed to populate low level stat of remote cur entry"
              "entry= "
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  } else {
    r = ll_remote_file_op();
    if (r < 0) {
      derr << ": failed to do low level remote file operation of remote cur "
              "entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    cur_entry = nullptr;
    return 0;
  }
  if (!replayer->turn_off_assert) {
    ceph_assert(cur_entry->fh.ll_info.p_info.inode != nullptr);
    ceph_assert(cur_entry->fh.ll_info.c_info.inode != nullptr);
    ceph_assert(!cur_entry->fh.ll_info.p_info.gap);
    ceph_assert(!cur_entry->fh.ll_info.c_info.gap);
  }
  r = ceph_ll_open_snapdiff(replayer->m_local_mount,
                            cur_entry->fh.ll_info.p_info.inode.get(),
                            cur_entry->fh.ll_info.c_info.inode.get(),
                            &cur_entry->info, replayer->m_local_perms);

  if (r != 0) {
    derr << ": failed to do low level openning of snapdiff between diff base's "
            "cur entry="
         << abs_path(registry->dir_root, cur_entry->epath, (*fh.m_prev).first,
                     replayer->m_cct)
         << " and local cur snapshot's entry="
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  ceph_snapdiff_entry_t sd_entry;
  auto& snapdiff_map = cur_entry->snapdiff_map;
  while (true) {
    r = 0;
    if (replayer->should_backoff(registry, &r)) {
      break;
    }
    r = ceph_readdir_snapdiff(&cur_entry->info, &sd_entry);
    if (r < 0) {
      derr << ": failed to read snapdiff entry between snapdiff of local "
              "snapshot's cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << "and diff base's cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, (*fh.m_prev).first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      break;
    }
    if (r == 0) {
      break;
    }
    std::string d_name = sd_entry.dir_entry.d_name;
    if (d_name == "." || d_name == "..") {
      continue;
    }
    auto it = snapdiff_map.find(d_name);
    if (it == snapdiff_map.end()) {
      snapdiff_map[d_name] = {
          ((sd_entry.snapid == (*fh.m_prev).second) ? -1 : +1),
          ((sd_entry.snapid == (*fh.m_prev).second)
               ? (int)sd_entry.dir_entry.d_type
               : -1)};
    } else {
      if (it->second.first == 0 ||
          (it->second.first == -1 && sd_entry.snapid == (*fh.m_prev).second) ||
          (it->second.first == +1 && sd_entry.snapid == fh.m_current.second)) {
        continue;
      }
      it->second.first = 0;
      if (sd_entry.snapid == (*fh.m_prev).second) {
        it->second.second = (int)sd_entry.dir_entry.d_type;
      }
    }
  }
  int close_err = ceph_close_snapdiff(&cur_entry->info);
  if (close_err < 0) {
    derr << ": failed to close snapdiff for directory="
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << ": " << cpp_strerror(close_err) << dendl;
  }
  if (r == 0) {
    cur_entry->is_snapdiff = true;
    cur_entry->set_remote_synced();
    m_sync_stack.emplace(std::move(cur_entry));
  }
  cur_entry = nullptr;
  return r < 0 ? r : 0;
}

int DirSnapDiffSync::sync_current_entry() {
  int r = 0;
  bool failed_prev =
      (sync_stat->synced_snap_count == 0 || sync_stat->nr_failures > 0);
  /*
  Our goal here, when this is a fresh syncing we will go for DirSnapDiffSync.
  When we already know that previous sync failed, then our goal is to, for the
  unchanged part(same as previous snapshot) we will scan through DirSnapDiffSync
  for other parts we will scan through DirBruteDiffSync comparing with the
  remote state(more specifically keeping remote as diff base). With this
  strategy we will get rid of transferring already transferred file for a failed
  scenario. Also, we are traversing the unchanged part(between previous and
  current snapshot) of the tree using snapdiff.

  Scenario when previous sync failed:
  1. For file, we completely skipped file blockdiff strategy and based on
    remote we synced the file. Which will eventually save us from already
    synced file.
  2. For directory, we used local previous snapshot as diff base for
    change mask building to find out whether is a newly created entry
    (or previous snapshot has same entry with different type). Some cases are
    give below,
    * If directory doesn't exist in prev snapshot, it might be possible
      that remote state has some patial subtree under that directory. So
      we let DirBruteDiffSync class to handle by using remote diff base
      by sending registry->remotediff_fh.
    * Same case for when entry type is different in previous snapshot
    * If both is not the case, then we went for snapdiff optimized strategy.

  Scenario when previous sync didn't fail:
    For every new entry or entry need to be purged in remote before creating
    We let DirBruteDiffSync class handle this matter as we know snapdiff
    has no impact here. And as remote state is not corrupted, we let
  DirBruteDiffSync class to use local previous snapshot as diff base.
  */

  r = populate_current_stat(fh);
  if (r < 0) {
    return r;
  }

  r = populate_change_mask(fh);
  if (r < 0) {
    return r;
  }

  if (cur_entry->create_fresh() || cur_entry->purge_remote()) {
    SyncMechanism *syncm = nullptr;
    if (failed_prev) {
      cur_entry->reset_change_mask();
      cur_entry->set_is_snapdiff(false);
    }
    syncm = new DirBruteDiffSync(
        m_local, std::move(cur_entry), registry, sync_stat,
        failed_prev ? registry->remotediff_fh : fh, replayer);
    registry->sync_pool->sync_direct(syncm, local_stat, local_batch);
    return 0;
  }

  if (S_ISDIR(cur_entry->stx.stx_mode)) { // is a directory
    r = replayer->remote_mkdir(cur_entry, fh, sync_stat, local_stat);
    if (r < 0) {
      return r;
    }
    local_stat->inc_dir_scanned_count(sync_stat->current_stat,
                                      replayer->stat_flush_counter_gap);
  } else {
    r = replayer->remote_file_op(cur_entry, registry, sync_stat, local_stat,
                                 fh, local_batch);
    cur_entry = nullptr;
    return r;
  }
  r = ceph_open_snapdiff(fh.p_mnt, registry->dir_root.c_str(),
                         cur_entry->epath.c_str(), (*fh.m_prev).first.c_str(),
                         fh.m_current.first.c_str(), &cur_entry->info);
  if (r != 0) {
    derr << ": failed to open snapdiff, entry=" << cur_entry->epath
         << ", r=" << r << dendl;
    return r;
  }
  cur_entry->set_remote_synced();
  m_sync_stack.emplace(std::move(cur_entry));
  cur_entry = nullptr;
  return 0;
}

void DirSnapDiffSync::finish_sync() {

  while (!m_sync_stack.empty()) {
    auto &entry = m_sync_stack.top();
    if (entry->is_directory() &&
        !(m_sync_stack.size() == 1 && entry->epath == ".")) {
      dout(20) << ": closing local directory=" << entry->epath << dendl;
      if (ceph_close_snapdiff(&(entry->info)) < 0) {
        derr << ": failed to close snapdiff directory=" << entry->epath
             << dendl;
      }
    }

    m_sync_stack.pop();
  }
}

int DirBruteDiffSync::ll_go_next() {
  int r = 0;
  while (!m_sync_stack.empty()) {
    std::shared_ptr<PeerReplayer::SyncEntry> &entry = m_sync_stack.top();
    std::string e_name;
    struct ceph_statx stx;
    struct dirent de;
    InodeRawPtr c_inode_raw = nullptr;
    while (true) {
      if (replayer->should_backoff(registry, &r)) {
        return r;
      }
      c_inode_raw = nullptr;
      r = ceph_readdirplus_r(replayer->m_local_mount, entry->udirp.get(), &de,
                             &stx, ll_cur_stat_mask(), replayer->sync_flags,
                             &c_inode_raw);
      if (r < 0) {
        derr << ": failed to read dir of local current snapshot's cur entry="
             << abs_path(registry->dir_root, entry->epath, fh.m_current.first,
                         replayer->m_cct)
             << ": " << cpp_strerror(r) << dendl;
        if (replayer->skip_error) {
          registry->set_failed(r);
          r = 0; break;
        }
        return r;
      }
      if (r == 0) {
        break;
      }
      auto d_name = std::string(de.d_name);
      if (d_name == "." || d_name == "..") {
        ceph_ll_forget(replayer->m_local_mount, c_inode_raw, 1);
        continue;
      }
      e_name = d_name;
      break;
    }
    if (r == 0) {
      dout(10) << ": done for directory=" << entry->epath << dendl;
      cache_size -= (int)entry->cache_map.size();
      m_sync_stack.pop();
      continue;
    }
    std::shared_ptr<PeerReplayer::SyncEntry> d_entry =
        std::make_shared<PeerReplayer::SyncEntry>(
            std::move(entry_path(entry->epath, e_name)), stx);
    d_entry->stat_known = true;
    d_entry->rollout(entry->fh, e_name, replayer);
    if (!replayer->turn_off_assert) {
      ceph_assert(c_inode_raw != nullptr);
    }
    d_entry->fh.ll_info.c_info.inode =
        create_inode_shared_ptr(replayer->m_local_mount, c_inode_raw);
    if (!entry->create_fresh() && !entry->purge_remote()) {
      auto it = entry->cache_map.find(e_name);
      if (it != entry->cache_map.end()) {
        d_entry->fh.ll_info.p_info.inode = std::move(it->second.p_inode);
        d_entry->pstx = it->second.pstx;
        d_entry->pstat_known = true;
        d_entry->prev_d_type =
            (S_ISDIR(d_entry->pstx.stx_mode) ? DT_DIR : DT_REG);
        entry->cache_map.erase(it);
        cache_size--;
        local_stat->inc_cache_hit(sync_stat->current_stat,
                                  replayer->stat_flush_counter_gap);
      } else if (entry->cache_map_complete) {
        // the diff base does not have it, no need to look
        d_entry->change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
      }
    } else {
      d_entry->change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
    }
    d_entry->change_mask |=
        entry->change_mask & PeerReplayer::SyncEntry::REPLACED;
    SyncMechanism *syncm =
        new DirBruteDiffSync(replayer->m_local_mount, std::move(d_entry),
                             registry, sync_stat, fh, replayer);
    if (try_spawning(syncm)) {
      continue;
    }
    break;
  }
  return 0;
}

int DirBruteDiffSync::go_next() {
  int r = 0;
  while (!m_sync_stack.empty()) {
    std::shared_ptr<PeerReplayer::SyncEntry> &entry = m_sync_stack.top();
    dout(20) << ": top of stack path=" << entry->epath << dendl;
    std::string e_name;
    struct dirent de;
    struct ceph_statx stx;
    while (true) {
      if (replayer->should_backoff(registry, &r)) {
        dout(0) << ": backing off r=" << r << dendl;
        return r;
      }
      r = ceph_readdirplus_r(m_local, entry->dirp, &de, &stx,
                             CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                                 CEPH_STATX_SIZE | CEPH_STATX_ATIME |
                                 CEPH_STATX_MTIME,
                             replayer->sync_flags, NULL);
      if (r < 0) {
        derr << ": failed to local read directory=" << entry->epath << dendl;
        if (replayer->skip_error) {
          registry->set_failed(r);
          r = 0; break;
        }
        return r;
      }
      if (r == 0) {
        break;
      }
      auto d_name = std::string(de.d_name);
      if (d_name != "." && d_name != "..") {
        e_name = d_name;
        break;
      }
    }
    if (r == 0) {
      dout(10) << ": done for directory=" << entry->epath << dendl;
      if (!(m_sync_stack.size() == 1 && entry->epath == ".")) {
        if (entry->dirp && ceph_closedir(m_local, entry->dirp) < 0) {
          derr << ": failed to close local directory=" << entry->epath << dendl;
        }
      }
      m_sync_stack.pop();
      change_mask_map_size -= (int)m_change_mask_map_stack.top().size();
      m_change_mask_map_stack.pop();
      continue;
    }
    std::shared_ptr<PeerReplayer::SyncEntry> &par_entry = m_sync_stack.top();
    auto &par_change_mask_map = m_change_mask_map_stack.top();
    uint64_t change_mask = 0;
    bool create_fresh = par_entry->create_fresh() || par_entry->purge_remote();

    if (!create_fresh) {
      auto it = par_change_mask_map.find(e_name);
      /*
        found in the map so, we don't need to do extra stat in prev
        snapshot or remote.
      */
      if (it != par_change_mask_map.end()) {
        change_mask = it->second;
        // we already take the change mask and deleting it from memory, to
        // insert more entry
        par_change_mask_map.erase(it);
        change_mask_map_size--;
        local_stat->inc_cache_hit(sync_stat->current_stat,
                                  replayer->stat_flush_counter_gap);
      }
    } else {
      change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
    }
    cur_entry = std::make_shared<PeerReplayer::SyncEntry>(
        entry_path(par_entry->epath, e_name), nullptr, stx, change_mask,
        par_entry->sync_is_snapdiff());

    // this will help us to avoid doing stat again in current snapshot
    // in populate_current_stat function.
    cur_entry->set_stat_known();
    SyncMechanism *syncm = new DirBruteDiffSync(
        m_local, std::move(cur_entry), registry, sync_stat, fh, replayer);
    if (try_spawning(syncm)) {
      continue;
    }
    r = 0;
    break;
  }
  return r;
}

int DirBruteDiffSync::ll_sync_current_entry() {
  int r = 0;
  bool failed_prev =
      (sync_stat->synced_snap_count == 0 || sync_stat->nr_failures > 0);

  r = ll_populate_cur_stat_and_cur_inode();
  if (r < 0) {
    derr << ": failed to populate low level stat and inode of cur snapshot's "
            "cur entry="
         << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                     replayer->m_cct)
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }

  if (S_ISDIR(cur_entry->stx.stx_mode) && cur_entry->udirp == nullptr) {
    // The mode and the owner came with the listing of the parent directory.  A
    // client may still have had a change of them.  If the MDS was not sure,
    // opening the directory asks it, and it waits for the client.
    r = replayer->ll_open_dirp(replayer->m_local_mount,
                               cur_entry->fh.ll_info.c_info.inode,
                               cur_entry->udirp, replayer->m_local_perms);
    if (r == 0) {
      r = ceph_ll_getattr(replayer->m_local_mount,
                          cur_entry->fh.ll_info.c_info.inode.get(),
                          &cur_entry->stx, ll_cur_stat_mask(),
                          AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                          replayer->m_local_perms);
    }
    if (r < 0) {
      derr << ": failed to do low level opendir of cur snapshot's cur entry="
           << abs_path(registry->dir_root, cur_entry->epath, fh.m_current.first,
                       replayer->m_cct)
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
  }

  if (S_ISDIR(cur_entry->stx.stx_mode) && !cur_entry->replaced() &&
      !cur_entry->create_fresh() && !cur_entry->epath.empty() &&
      registry->common_info.inode != nullptr) {
    struct ceph_statx ostx;
    int older_r = ll_stat_in_older_snapshot(ostx);
    if (older_r == 0 ? ostx.stx_ino != cur_entry->stx.stx_ino
                     : older_r != -ENOENT && older_r != -ENOTDIR) {
      // another directory, so there are other files below it
      cur_entry->change_mask |= PeerReplayer::SyncEntry::REPLACED;
    }
  }

  r = ll_populate_prev_stat_and_prev_inode();
  if (r < 0) {
    derr << ": failed to populate low level stat and inode of diff base's cur "
            "entry="
         << (fh.p_mnt == replayer->m_local_mount
                 ? abs_path(registry->dir_root, cur_entry->epath,
                            (*fh.m_prev).first, replayer->m_cct)
                 : abs_path(registry->dir_root, cur_entry->epath))
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }

  if (fh.p_mnt == replayer->m_local_mount && !cur_entry->create_fresh() &&
      !cur_entry->purge_remote() &&
      cur_entry->pstx.stx_ino != cur_entry->stx.stx_ino) {
    cur_entry->change_mask |= PeerReplayer::SyncEntry::REPLACED;
  }

  bool need_data_sync =
      !S_ISDIR(cur_entry->stx.stx_mode) &&
      (cur_entry->create_fresh() || cur_entry->purge_remote() ||
       (cur_entry->replaced() && fh.p_mnt == replayer->m_local_mount) ||
       (cur_entry->stx.stx_mtime != cur_entry->pstx.stx_mtime) ||
       (cur_entry->stx.stx_size != cur_entry->pstx.stx_size));

  if (failed_prev && fh.p_mnt == replayer->m_local_mount &&
      (cur_entry->create_fresh() || cur_entry->purge_remote() ||
       need_data_sync)) {
    cur_entry->fh.ll_info.p_info = cur_entry->fh.ll_info.r_info;
    // we need to re-calculate for remote
    cur_entry->change_mask &= PeerReplayer::SyncEntry::REPLACED;
    cur_entry->pstat_known = false; // we need to re-calculate for remote
    cur_entry->prev_d_type = -1;    // we need to re-calculate for remote
    SyncMechanism *syncm = new DirBruteDiffSync(
        replayer->m_local_mount, std::move(cur_entry), registry, sync_stat,
        registry->remotediff_fh, replayer);
    registry->sync_pool->sync_direct(syncm, local_stat, local_batch);
    cur_entry = nullptr;
    return 0;
  }

  ll_populate_remote_inode_with_diff_base();
  // if (fh.p_mnt == replayer->m_local_mount && fh.m_current.first == "snap_9") {
  //   dout(0) << ": --->" << cur_entry->epath
  //          << ", p_inode=" << cur_entry->fh.ll_info.p_info.inode
  //          << ", c_inode=" << cur_entry->fh.ll_info.c_info.inode
  //          << ", r_inode=" << cur_entry->fh.ll_info.r_info.inode
  //          << ", S_ISDIR(cur_entry->stx.stx_mode)=" << S_ISDIR(cur_entry->stx.stx_mode)
  //          << ", create_fresh=" << cur_entry->create_fresh()
  //          << ", purge_remote=" << cur_entry->purge_remote()
  //          << ", cur_entry->stx.stx_mtime=" << cur_entry->stx.stx_mtime
  //          << ", cur_entry->pstx.stx_mtime=" << cur_entry->pstx.stx_mtime
  //          << ", cur_entry->stx.stx_size=" << cur_entry->stx.stx_size
  //          << ", cur_entry->pstx.stx_size=" << cur_entry->pstx.stx_size
  //          << ", need_data_sync=" << need_data_sync
  //          << dendl;
  // }

  if (cur_entry->purge_remote() && !cur_entry->create_fresh()) {
    // Delete what is there.  That can be a whole tree, and other threads can help.
    // This entry comes next, as a new one.
    auto d_entry = std::make_shared<PeerReplayer::SyncEntry>(cur_entry->epath);
    d_entry->fh = cur_entry->fh;
    d_entry->prev_d_type = cur_entry->prev_d_type;
    cur_entry->change_mask |= PeerReplayer::SyncEntry::CREATE_FRESH;
    cur_entry->fh.ll_info.r_info.inode = nullptr;
    if (fh.p_mnt == replayer->m_remote_mount) {
      cur_entry->fh.ll_info.p_info.inode = nullptr;
    }
    SyncMechanism *then =
        new DirBruteDiffSync(replayer->m_local_mount, std::move(cur_entry),
                             registry, sync_stat, fh, replayer);
    cur_entry = nullptr;
    registry->sync_pool->delete_anyway(
        new LL_DeleteMechanism(replayer->m_local_mount, std::move(d_entry),
                               registry, sync_stat, fh, replayer, nullptr, then),
        local_stat, local_batch);
    return 0;
  }

  if (cur_entry->create_fresh()) {
    if (S_ISDIR(cur_entry->stx.stx_mode)) {
      r = ll_remote_mkdir();
      if (r < 0) {
        derr << ": failed to do low level mkdir of remote cur entry"
             << abs_path(registry->dir_root, cur_entry->epath) << ": "
             << cpp_strerror(r) << dendl;
        return r;
      }
    }
  }

  if (S_ISDIR(cur_entry->stx.stx_mode)) {
    r = ll_update_remote_stat();
    if (r < 0) {
      derr << ": failed to populate low level stat of remote cur entry"
              "entry= "
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  } else {
    r = ll_remote_file_op();
    if (r < 0) {
      derr << ": failed to do low level remote file operation of remote cur "
              "entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
    cur_entry = nullptr;
    return 0;
  }
  if (!cur_entry->create_fresh() && !cur_entry->purge_remote()) {
    r = ll_propagate_deleted_entries(cache_size);
    if (r < 0) {
      derr << ": failed to propagate deleted entries in remote cur entry="
           << abs_path(registry->dir_root, cur_entry->epath) << ": "
           << cpp_strerror(r) << dendl;
      return r;
    }
  }
  cur_entry->set_remote_synced();
  m_sync_stack.emplace(std::move(cur_entry));
  cur_entry = nullptr;
  return 0;
}

int DirBruteDiffSync::sync_current_entry() {
  bool failed_prev =
      (sync_stat->synced_snap_count == 0 || sync_stat->nr_failures > 0);
  int r = 0, rem_r = 0;
  r = populate_current_stat(fh);
  if (r < 0) {
    return r;
  }

  r = populate_change_mask(fh);
  if (r < 0) {
    return r;
  }

  if (failed_prev && fh.p_mnt == m_local &&
      (cur_entry->create_fresh() || cur_entry->purge_remote())) {
    // dout(0) << ": remote fix-->" << cur_entry->epath << dendl;
    cur_entry->reset_change_mask();
    cur_entry->set_is_snapdiff(false);
    SyncMechanism *syncm =
        new DirBruteDiffSync(m_local, std::move(cur_entry), registry, sync_stat,
                             registry->remotediff_fh, replayer);
    registry->sync_pool->sync_direct(syncm, local_stat, local_batch);
    return 0;
  }

  if (cur_entry->purge_remote()) {
    rem_r = replayer->cleanup_remote_entry(
        cur_entry->epath, registry, fh, sync_stat, local_stat,
        cur_entry->wasnt_dir_in_prev_snapshot());
    if (rem_r < 0 && rem_r != -ENOENT) {
      derr << ": failed to cleanup remote entry=" << cur_entry->epath << ": "
           << cpp_strerror(rem_r) << dendl;
      r = rem_r;
      return r;
    }
  }
  if (S_ISDIR(cur_entry->stx.stx_mode)) {
    r = replayer->remote_mkdir(cur_entry, fh, sync_stat, local_stat);
    if (r < 0) {
      return r;
    }
    local_stat->inc_dir_scanned_count(sync_stat->current_stat,
                                      replayer->stat_flush_counter_gap);
  } else {
    r = replayer->remote_file_op(cur_entry, registry, sync_stat, local_stat, fh,
                                 local_batch);
    cur_entry = nullptr;
    return r;
  }
  r = opendirat(m_local, fh.c_fd, cur_entry->epath, AT_SYMLINK_NOFOLLOW,
                &cur_entry->dirp);
  if (r < 0) {
    derr << ": failed to open local directory=" << cur_entry->epath << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  std::unordered_map<std::string, unsigned int> change_mask_map;

  /*
    when cur_entry is fresh or entry in previous snapshot need to
    be purged, then we don't need unnecessary propagate_deleted_entries
    Saving some api calls.
  */

  if (!cur_entry->create_fresh() && !cur_entry->purge_remote()) {
    r = replayer->propagate_deleted_entries(
        cur_entry->epath, registry, sync_stat, fh, change_mask_map,
        change_mask_map_size, local_stat, local_batch);
    if (r < 0 && r != -ENOENT) {
      derr << ": failed to propagate missing dirs: " << cpp_strerror(r)
           << dendl;
      return r;
    }
  }

  cur_entry->set_remote_synced();
  m_sync_stack.emplace(std::move(cur_entry));
  m_change_mask_map_stack.emplace(std::move(change_mask_map));
  return 0;
}

void DirBruteDiffSync::finish_sync() {
  dout(20) << dendl;

  while (!m_sync_stack.empty()) {
    auto &entry = m_sync_stack.top();
    if (entry && entry->is_directory() &&
        !(m_sync_stack.size() == 1 && entry->epath == ".")) {
      dout(20) << ": closing local directory=" << entry->epath << dendl;
      if (ceph_closedir(m_local, entry->dirp) < 0) {
        derr << ": failed to close local directory=" << entry->epath << dendl;
      }
    }

    m_sync_stack.pop();
  }
}

// only for the status
int PeerReplayer::get_r_stats(const std::string &dir_path, uint64_t &rfiles,
                              uint64_t &rbytes) {
  auto get = [&](const char *name, uint64_t &value) {
    char buf[32];
    int r = ceph_getxattr(m_local_mount, dir_path.c_str(), name, buf,
                          sizeof(buf) - 1);
    if (r < 0) {
      derr << ": failed to read " << name << " xattr for directory=" << dir_path
           << ": " << cpp_strerror(r) << dendl;
      return r;
    }
    r = parse_number(buf, r, &value);
    dout(0) << ": xattr " << name << "=" << value
            << " for directory=" << dir_path << dendl;
    return r;
  };
  int r = get("ceph.dir.rfiles", rfiles);
  return r < 0 ? r : get("ceph.dir.rbytes", rbytes);
}

// The root is not in any listing.  sync_perms() gives it the mode of the live
// directory, but the snapshot needs the one that the directory had then.
int PeerReplayer::ll_sync_root_attributes(DirRegistry *registry) {
  const auto &info = registry->remotediff_fh.ll_info;
  int mask = CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID;
  struct ceph_statx cstx, rstx;
  int r = ceph_ll_getattr(m_local_mount, info.c_info.inode.get(), &cstx, mask,
                          sync_flags, m_local_perms);
  if (r == 0) {
    r = ceph_ll_getattr(m_remote_mount, info.r_info.inode.get(), &rstx, mask,
                        AT_SYMLINK_NOFOLLOW, m_remote_perms);
  }
  if (r == 0 &&
      (cstx.stx_mode != rstx.stx_mode || cstx.stx_uid != rstx.stx_uid ||
       cstx.stx_gid != rstx.stx_gid)) {
    r = ceph_ll_setattr(m_remote_mount, info.r_info.inode.get(), &cstx,
                        CEPH_SETATTR_MODE | CEPH_SETATTR_UID | CEPH_SETATTR_GID,
                        m_remote_perms);
  }
  if (r < 0) {
    derr << ": failed to set the attributes of the remote directory="
         << registry->dir_root << ": " << cpp_strerror(r) << dendl;
  }
  return r;
}

int PeerReplayer::ll_do_synchronize(const std::string &dir_root,
                                    const Snapshot &current,
                                    boost::optional<Snapshot> prev) {
  dout(0)
      << "cephfs_mirror_file_sync_thread="
      << g_ceph_context->_conf.get_val<uint64_t>(
             "cephfs_mirror_file_sync_thread")
      << ", cephfs_mirror_dir_scanning_thread=" << dir_scanning_thread
      << ", cephfs_mirror_remote_delete_threads=" << remote_delete_threads
      << ", cephfs_mirror_remote_diff_base_upon_start="
      << remote_diff_base_upon_start
      << ", cephfs_mirror_sync_latest_snapshot=" << sync_latest_snapshot
      << ", cephfs_mirror_thread_pool_queue_size=" << thread_pool_queue_size
      << ", cephfs_mirror_max_element_in_cache_per_thread="
      << max_element_in_cache_per_thread
      << ", cephfs_mirror_start_syncing=" << start_syncing
      << ", cephfs_mirror_max_concurrent_directory_syncs="
      << max_concurrent_directory_syncs
      << ", cephfs_mirror_use_snapdiff_api=" << use_snapdiff_api
      << ", cephfs_mirror_lock_directory_before_sync="
      << lock_directory_before_sync
      << ", cephfs_mirror_remote_timeout=" << remote_timeout
      << ", cephfs_mirror_local_timeout=" << local_timeout
      << ", mds_session_blocklist_on_timeout="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_timeout")
      << ", mds_session_blocklist_on_evict="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_evict")
      << ", client_reconnect_stale="
      << g_ceph_context->_conf.get_val<bool>("client_reconnect_stale")
      << ", client_tick_interval="
      << g_ceph_context->_conf.get_val<std::chrono::seconds>(
             "client_tick_interval")
      << ", client_cache_size=" << g_ceph_context->_conf->client_cache_size
      << ", cephfs_mirror_max_consecutive_failures_before_remote_sync="
      << max_consecutive_failures_before_remote_sync
      << ", cephfs_mirror_skip_error=" << skip_error
      << ", cephfs_mirror_use_low_level_api=" << use_low_level_api
      << ", cephfs_mirror_use_at_statx_dont_sync=" << use_at_statx_dont_sync
      << ", cephfs_mirror_stat_flush_counter_gap=" << stat_flush_counter_gap
      << ", cephfs_mirror_turn_off_assert=" << turn_off_assert
      << ", cephfs_mirror_snap_prefix=" << snap_prefix
      << ", cephfs_mirror_sync_from_remote=" << sync_from_remote
      << ", cephfs_mirror_enable_local_batching=" << enable_local_batching
      << ", cephfs_mirror_local_batch_size=" << local_batch_size
      << ", cephfs_mirror_reset_inode_before_submission=" << reset_inode_before_submission
      << dendl;
  // ceph_assert(sync_flags == AT_SYMLINK_NOFOLLOW);
  // sync_flags = AT_SYMLINK_NOFOLLOW;

  dout(0) << ": sync start-->" << dir_root << ",cur_snap= " << current.first
          << ", diff_base=" << (prev ? (*prev).first : "remote") << dendl;
  dout(20) << ": dir_root=" << dir_root << ", current=" << current << dendl;
  std::unique_lock<ceph::mutex> lock(m_lock);
  DirRegistry *registry = m_registered.at(dir_root);
  auto sync_stat = m_snap_sync_stats.at(dir_root);
  // not registry->canceled: the directory may have been removed in the meantime
  registry->dir_root = dir_root, registry->failed = false;
  registry->failed_reason = 0;
  registry->snap_seen = ceph::mono_clock::zero();
  lock.unlock();

  int r = ll_pre_sync_check_and_open_registry_inodes(dir_root, current, prev,
                                                     registry);
  if (r < 0) {
    derr << ": cannot proceed with pre-sync error for directory=" << dir_root
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  if (registry->snapdiff_fh.ll_info.p_info.inode == nullptr) {
    r = set_snap_id_attr(dir_root, "ceph.mirror.diff_base", 0);
    if (r < 0) {
      return r;
    }
  }

  std::string cur_snap_path = snapshot_path(m_cct, dir_root, current.first);
  uint64_t rfiles = 0, rbytes = 0;
  get_r_stats(cur_snap_path, rfiles, rbytes);
  lock.lock();
  if (should_backoff(registry, &r)) {
    // nobody could stop it before
    return r;
  }
  sync_stat->reset_stats(-1); // of an attempt that has failed
  registry->sync_start(file_mirror_pool.sync_start(dir_root, sync_stat, true));
  sync_stat->start(rfiles, rbytes);
  registry->sync_pool = std::make_unique<DirSyncPool>(
      dir_scanning_thread, remote_delete_threads, thread_pool_queue_size,
      dir_root, m_peer, sync_stat, this, registry);
  registry->sync_pool->set_low_level(true);
  registry->sync_pool->activate();
  lock.unlock();

  SyncMechanism *syncm = nullptr;
  std::shared_ptr<SyncEntry> cur_entry =
      std::make_shared<SyncEntry>("");
  cur_entry->fh = (registry->snapdiff_fh.ll_info.p_info.inode == nullptr)
                      ? registry->remotediff_fh
                      : registry->snapdiff_fh;

  std::shared_ptr <SyncEntry> root_entry = cur_entry;

  if (registry->snapdiff_fh.ll_info.p_info.inode != nullptr) {
    if (use_snapdiff_api) {
      sync_stat->set_diff_base("ll_local_snapdiff_diff_base_" +
                                            (*prev).first);
      dout(0) << ": started syncing of dir_root=" << dir_root
              << ", using snapdiff api" << dendl;
      syncm = new DirSnapDiffSync(m_local_mount, std::move(cur_entry), registry,
                                  sync_stat, registry->snapdiff_fh, this);
    } else {
      sync_stat->set_diff_base("ll_local_legacy_diff_base_" +
                                            (*prev).first);
      dout(0) << ": started syncing of dir_root=" << dir_root
              << ", using legacy calculation" << dendl;
      syncm =
          new DirBruteDiffSync(m_local_mount, std::move(cur_entry), registry,
                               sync_stat, registry->snapdiff_fh, this);
    }
  } else {
    dout(0) << ": started syncing of dir_root=" << dir_root
            << ", using remote as diff base" << dendl;
    sync_stat->set_diff_base("ll_remote");
    syncm = new DirBruteDiffSync(m_local_mount, std::move(cur_entry), registry,
                                 sync_stat, registry->remotediff_fh, this);
  }
  LocalSyncStat local_stat;
  std::queue <FileSyncMechanism*> local_batch;
  registry->sync_pool->sync_anyway(syncm, &local_stat, &local_batch);
  registry->wait_for_sync_finish();

  auto older_snap = registry->get_diff_base();
  if (!older_snap && registry->looked_into_older) {
    older_snap = registry->common_snap;
  }
  if (older_snap && !should_backoff(registry, &r)) {
    // Nobody asks the older snapshot any more, so it can go now.  But if that has
    // happened before, or if its name belongs to another one, the answers were wrong.
    r = check_snapshot(dir_root, *older_snap);
    if (r < 0) {
      registry->set_failed(r);
    }
  }
  registry->scanned = r == 0;

  if (!local_batch.empty()) {
    file_mirror_pool.sync_file_data(&local_batch,
                                    registry->get_file_sync_queue_idx());
  }
  registry->sync_pool->sync_finish();
  int file_sync_queue_idx = registry->get_file_sync_queue_idx();
  file_mirror_pool.sync_finish(file_sync_queue_idx, dir_root);
  lock.lock();
  // remove_directory() must not stop the queue of the next one
  registry->file_sync_queue_idx = -2;
  file_mirror_pool.sync_cleanup(file_sync_queue_idx);
  registry->sync_pool->deactivate();
  registry->sync_pool = nullptr;
  local_stat.flush(sync_stat->current_stat);
  lock.unlock();
  should_backoff(registry, &r);
  if (registry->failed) {
    r = registry->failed_reason;
  }
  if (r == 0) {
    r = ll_sync_root_attributes(registry);
  }
  dout(0) << ": sync done-->" << dir_root << ", " << current.first
          << ", r=" << r << dendl;
  return r;
}

int PeerReplayer::do_synchronize(const std::string &dir_root, const Snapshot &current,
                                 boost::optional<Snapshot> prev) {
  dout(0)
      << "cephfs_mirror_file_sync_thread="
      << g_ceph_context->_conf.get_val<uint64_t>(
             "cephfs_mirror_file_sync_thread")
      << ", cephfs_mirror_dir_scanning_thread=" << dir_scanning_thread
      << ", cephfs_mirror_remote_delete_threads=" << remote_delete_threads
      << ", cephfs_mirror_remote_diff_base_upon_start="
      << remote_diff_base_upon_start
      << ", cephfs_mirror_sync_latest_snapshot=" << sync_latest_snapshot
      << ", cephfs_mirror_thread_pool_queue_size=" << thread_pool_queue_size
      << ", cephfs_mirror_max_element_in_cache_per_thread="
      << max_element_in_cache_per_thread
      << ", cephfs_mirror_start_syncing=" << start_syncing
      << ", cephfs_mirror_max_concurrent_directory_syncs="
      << max_concurrent_directory_syncs
      << ", cephfs_mirror_use_snapdiff_api=" << use_snapdiff_api
      << ", cephfs_mirror_lock_directory_before_sync="
      << lock_directory_before_sync
      << ", cephfs_mirror_remote_timeout=" << remote_timeout
      << ", cephfs_mirror_local_timeout=" << local_timeout
      << ", mds_session_blocklist_on_timeout="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_timeout")
      << ", mds_session_blocklist_on_evict="
      << g_ceph_context->_conf.get_val<bool>("mds_session_blocklist_on_evict")
      << ", client_reconnect_stale="
      << g_ceph_context->_conf.get_val<bool>("client_reconnect_stale")
      << ", client_tick_interval="
      << g_ceph_context->_conf.get_val<std::chrono::seconds>(
             "client_tick_interval")
      << ", client_cache_size=" << g_ceph_context->_conf->client_cache_size
      << ", cephfs_mirror_max_consecutive_failures_before_remote_sync="
      << max_consecutive_failures_before_remote_sync
      << ", cephfs_mirror_skip_error=" << skip_error
      << ", cephfs_mirror_use_low_level_api=" << use_low_level_api
      << ", cephfs_mirror_use_at_statx_dont_sync=" << use_at_statx_dont_sync
      << ", cephfs_mirror_stat_flush_counter_gap=" << stat_flush_counter_gap
      << ", cephfs_mirror_turn_off_assert=" << turn_off_assert
      << ", cephfs_mirror_snap_prefix=" << snap_prefix
      << ", cephfs_mirror_sync_from_remote=" << sync_from_remote
      << ", cephfs_mirror_enable_local_batching=" << enable_local_batching
      << ", cephfs_mirror_local_batch_size=" << local_batch_size
      << ", cephfs_mirror_reset_inode_before_submission=" << reset_inode_before_submission
      << dendl;

  dout(0) << ": sync start-->" << dir_root << ",cur_snap= " << current.first
          << ", diff_base=" << (prev ? (*prev).first : "remote") << dendl;
  dout(20) << ": dir_root=" << dir_root << ", current=" << current << dendl;
  std::unique_lock<ceph::mutex> lock(m_lock);
  DirRegistry *registry = m_registered.at(dir_root);
  auto sync_stat = m_snap_sync_stats.at(dir_root);
  lock.unlock();
  int r = pre_sync_check_and_open_handles(dir_root, current, prev,
                                          &registry->snapdiff_fh,
                                          &registry->remotediff_fh);
  if (r < 0) {
    dout(5) << ": cannot proceed with sync: " << cpp_strerror(r) << dendl;
    return r;
  }
  registry->dir_root = dir_root, registry->failed = false;
  registry->failed_reason = 0;
  FHandles *fh;
  if (registry->snapdiff_fh.p_fd >= 0) {
    fh = &registry->snapdiff_fh;
  } else {
    fh = &registry->remotediff_fh;
  }

  auto close_p_fd = [&registry]() {
    if (registry->snapdiff_fh.p_fd >= 0) {
      ceph_close(registry->snapdiff_fh.p_mnt, registry->snapdiff_fh.p_fd);
    }
    if (registry->remotediff_fh.p_fd >= 0) {
      ceph_close(registry->remotediff_fh.p_mnt, registry->remotediff_fh.p_fd);
    }
  };

  if (registry->snapdiff_fh.p_fd < 0) {
    r = set_snap_id_attr(dir_root, "ceph.mirror.diff_base", 0);
    if (r < 0) {
      ceph_close(m_local_mount, fh->c_fd);
      close_p_fd();
      return r;
    }
  }

  struct ceph_statx stx;
  r = ceph_fstatx(m_local_mount, fh->c_fd, &stx,
                  CEPH_STATX_MODE | CEPH_STATX_UID | CEPH_STATX_GID |
                      CEPH_STATX_SIZE | CEPH_STATX_MTIME,
                  sync_flags);
  if (r < 0) {
    derr << ": failed to stat snap=" << current.first << ": " << cpp_strerror(r)
         << dendl;
    ceph_close(m_local_mount, fh->c_fd);
    close_p_fd();
    return r;
  }

  std::string cur_snap_path = snapshot_path(m_cct, dir_root, current.first);
  uint64_t rfiles = 0, rbytes = 0;
  get_r_stats(cur_snap_path, rfiles, rbytes);

  SyncMechanism *syncm;
  std::shared_ptr <SyncEntry> root_entry;

  lock.lock();
  dout(0) << ": Number of dir scanning threads=" << dir_scanning_thread
          << dendl;
  registry->sync_start(file_mirror_pool.sync_start(dir_root, sync_stat));
  sync_stat->start(rfiles, rbytes);
  registry->sync_pool = std::make_unique<DirSyncPool>(
      dir_scanning_thread, remote_delete_threads, thread_pool_queue_size,
      dir_root, m_peer, sync_stat, this, registry);
  registry->sync_pool->activate();
  lock.unlock();

  if (registry->snapdiff_fh.p_fd >= 0) {
    // dout(0) << ": snapdiff-->" << dendl;
    std::shared_ptr<SyncEntry> cur_entry;
    if (use_snapdiff_api) {
      sync_stat->set_diff_base("local_snapdiff_diff_base_" +
                                            (*prev).first);
      cur_entry =
          std::make_shared<SyncEntry>(".", ceph_snapdiff_info(), stx, 0);
    } else {
      sync_stat->set_diff_base("local_legacy_diff_base_" +
                                            (*prev).first);
      cur_entry = std::make_shared<SyncEntry>(".", nullptr, stx, 0, true);
    }
    cur_entry->set_stat_known();
    root_entry = cur_entry;

    if (use_snapdiff_api) {
      dout(0) << ": started syncing of dir_root=" << dir_root << ", using snapdiff api" << dendl;
      syncm = new DirSnapDiffSync(m_local_mount, std::move(cur_entry), registry,
                                  sync_stat, registry->snapdiff_fh, this);
    } else {
      dout(0) << ": started syncing of dir_root=" << dir_root
              << ", using snapdiff legacy calculation" << dendl;
      syncm =
          new DirBruteDiffSync(m_local_mount, std::move(cur_entry), registry,
                               sync_stat, registry->snapdiff_fh, this);
    }
  } else {
    dout(0) << ": started syncing of dir_root=" << dir_root
            << ", using remote as diff base" << dendl;
    sync_stat->set_diff_base("remote");
    std::shared_ptr<SyncEntry> cur_entry =
        std::make_shared<SyncEntry>(".", nullptr, stx, 0, false);
    cur_entry->set_stat_known();
    root_entry = cur_entry;
    syncm = new DirBruteDiffSync(m_local_mount, std::move(cur_entry), registry,
                                 sync_stat, registry->remotediff_fh, this);
  }
  LocalSyncStat local_stat;
  std::queue <FileSyncMechanism*> local_batch;
  registry->sync_pool->sync_anyway(syncm, &local_stat, &local_batch);
  registry->wait_for_sync_finish();
  registry->scanned = true;

  if (!local_batch.empty()) {
    file_mirror_pool.sync_file_data(&local_batch,
                                    registry->get_file_sync_queue_idx());
  }
  registry->sync_pool->sync_finish();
  int file_sync_queue_idx = registry->get_file_sync_queue_idx();
  file_mirror_pool.sync_finish(file_sync_queue_idx, dir_root);
  lock.lock();
  // remove_directory() must not stop the queue of the next one
  registry->file_sync_queue_idx = -2;
  file_mirror_pool.sync_cleanup(file_sync_queue_idx);
  registry->sync_pool->deactivate();
  registry->sync_pool = nullptr;
  lock.unlock();

  if (!prev || registry->snapdiff_fh.p_fd < 0 || !use_snapdiff_api) {
    if (root_entry->dirp &&
        ceph_closedir(m_local_mount, root_entry->dirp) < 0) {
      derr << ": failed to close local directory=." << dendl;
    }
  } else if (ceph_close_snapdiff(&root_entry->info) < 0) {
    derr << ": failed to close local directory=." << dendl;
  }

  should_backoff(registry, &r);
  if (registry->failed) {
    r = registry->failed_reason;
  }

  dout(20) << " cur:" << fh->c_fd
           << " prev:" << fh->p_fd
           << " ret = " << r
           << dendl;

  // @FHandles.r_fd_dir_root is closed in @unregister_directory since
  // its used to acquire an exclusive lock on remote dir_root.

  // c_fd has been used in ceph_fdopendir call so
  // there is no need to close this fd manually.
  ceph_close(m_local_mount, fh->c_fd);
  close_p_fd();
  dout(0) << ": sync done-->" << dir_root << ", " << current.first << dendl;

  return r;
}

int PeerReplayer::synchronize(const std::string &dir_root,
                              const Snapshot &current,
                              boost::optional<Snapshot> prev,
                              bool *took_snapshot) {
  dout(20) << ": dir_root=" << dir_root << ", current=" << current << dendl;
  if (prev) {
    dout(20) << ": prev=" << prev << dendl;
  }

  std::unique_lock<ceph::mutex> lock(m_lock);
  DirRegistry *registry = m_registered.at(dir_root);
  registry->repair = sync_from_remote;
  lock.unlock();
  registry->lost_changes = get_mount_status(m_remote_mount).lost_changes;
  // nothing of the last snapshot may be left
  registry->snapdiff_fh = FHandles();
  registry->remotediff_fh = FHandles();
  registry->common_info = FHandles::LL_Fhandle_Info::InodeInfo();
  registry->common_snap = {"", 0};
  registry->looked_into_older = false;
  registry->scanned = false;
  registry->birth_times = BirthTimes();

  int sync_r = 0, r = 0;
  sync_r = use_low_level_api ? ll_do_synchronize(dir_root, current, prev)
                             : do_synchronize(dir_root, current, prev);

  // snap sync failed -- bail out!
  if (sync_r < 0) {
    // With skip_error, errors of single files do not matter.  But without the scan, or
    // with wrong answers, the snapshot would be worth nothing.
    if (!skip_error || !registry->scanned || should_backoff(registry, &r)) {
      return sync_r;
    }
  }

  // The files only waited for their data.  Now get everything to the disks of the
  // remote cluster, so that the snapshot has it.
  r = ceph_sync_fs(m_remote_mount);
  if (r < 0) {
    derr << ": failed to sync the remote file system for dir_root=" << dir_root
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  if (get_mount_status(m_remote_mount).lost_changes != registry->lost_changes) {
    // the MDS has dropped our session, and with it changes that it had not on
    // disk yet
    derr << ": changes of the remote directory have been lost, dir_root="
         << dir_root << dendl;
    return -EIO;
  }
  r = check_snapshot(dir_root, current, registry->get_diff_base());
  if (r < 0) {
    return r;
  }
  if (should_backoff(registry, &r)) {
    return r;
  }

  auto cur_snap_id_str{stringify(current.second)};
  const auto &birth_times = registry->birth_times;
  auto birth_times_str = stringify(birth_times.since) + " " +
                         stringify((int)birth_times.seeded);
  std::vector<snap_metadata> snap_meta = {
      {PRIMARY_SNAP_ID_KEY.c_str(), cur_snap_id_str.c_str()}};
  if (birth_times.known()) {
    snap_meta.push_back(
        {BIRTH_TIMES_SINCE_KEY.c_str(), birth_times_str.c_str()});
  }
  r = ceph_mksnap(m_remote_mount, dir_root.c_str(), current.first.c_str(), 0755,
                  snap_meta.data(), snap_meta.size());
  if (r < 0) {
    derr << ": failed to snap remote directory dir_root=" << dir_root << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  *took_snapshot = true;
  r = set_snap_id_attr(dir_root, "ceph.mirror.diff_base", current.second);
  if (r < 0) {
    return r;
  }

  r = set_snap_id_attr(dir_root, "ceph.mirror.dirty_snap_id", 0);
  if (r < 0) {
    return r;
  }

  if (birth_times.known()) {
    // for the time when this snapshot is gone, an error does no harm
    registry->birth_times.snap_id = current.second;
    set_birth_times(dir_root, birth_times);
  }

  return (sync_r < 0 ? sync_r : r);
}

// Every remote snapshot that we take has the birth times in its metadata.  An xattr of
// the directory also has them, together with the id of our newest snapshot: for the time
// before the first one, and when all of them are gone.  If there is a newer snapshot
// without them, others have made copies here.
PeerReplayer::BirthTimes
PeerReplayer::get_birth_times(const std::string &dir_root,
                              const Snapshot &remote_snap) {
  BirthTimes birth_times;
  birth_times.snap_id = remote_snap.second;
  int r = 0;
  if (remote_snap.second != 0) {
    snap_info info;
    auto snap_path = snapshot_path(m_cct, dir_root, remote_snap.first);
    r = ceph_get_snap_info(m_remote_mount, snap_path.c_str(), &info);
    if (r < 0) {
      derr << ": failed to fetch remote snap info for snap_path=" << snap_path
           << ": " << cpp_strerror(r) << dendl;
      return birth_times;
    }
    std::string value;
    if (info.nr_snap_metadata) {
      value = decode_snap_metadata(info.snap_metadata,
                                   info.nr_snap_metadata)[BIRTH_TIMES_SINCE_KEY];
      ceph_free_snap_info_buffer(&info);
    }
    char *end;
    uint64_t since = std::strtoull(value.c_str(), &end, 10);
    if (since) {
      birth_times.since = since;
      birth_times.seeded = std::strtoull(end, nullptr, 10);
      return birth_times;
    }
  }

  char val[96];
  r = ceph_getxattr(m_remote_mount, dir_root.c_str(),
                    BIRTH_TIMES_SINCE_XATTR.c_str(), val, sizeof(val) - 1);
  if (r > 0) {
    val[r] = '\0';
    char *end;
    uint64_t since = std::strtoull(val, &end, 10);
    bool seeded = std::strtoull(end, &end, 10);
    uint64_t snap_id = std::strtoull(end, nullptr, 10);
    if (since && snap_id >= remote_snap.second) {
      if (remote_snap.second == 0 && snap_id != 0) {
        dout(0) << ": no common snapshot is left for dir_root=" << dir_root
                << ", all files get copied again whose copies have not got the birth"
                << " time of the source.  If the source was restored from the remote"
                << " side with another program, remove the xattr '"
                << BIRTH_TIMES_SINCE_XATTR << "' of the remote directory" << dendl;
      }
      birth_times.since = since;
      birth_times.seeded = seeded;
      birth_times.snap_id = snap_id;
      return birth_times;
    }
  }
  if (r >= 0 || r == -ENODATA) {
    birth_times.since = ceph_clock_now().sec();
    birth_times.seeded = remote_snap.second == 0;
    r = set_birth_times(dir_root, birth_times);
  } else {
    derr << ": failed to fetch '" << BIRTH_TIMES_SINCE_XATTR
         << "' for dir_root: " << dir_root << ": " << cpp_strerror(r) << dendl;
  }
  return r < 0 ? BirthTimes() : birth_times;
}

int PeerReplayer::set_birth_times(const std::string &dir_root,
                                  const BirthTimes &birth_times) {
  auto value = stringify(birth_times.since) + " " +
               stringify((int)birth_times.seeded) + " " +
               stringify(birth_times.snap_id);
  int r = ceph_setxattr(m_remote_mount, dir_root.c_str(),
                        BIRTH_TIMES_SINCE_XATTR.c_str(), value.c_str(),
                        value.size(), 0);
  if (r < 0) {
    derr << ": error setting '" << BIRTH_TIMES_SINCE_XATTR
         << "' on dir_root=" << dir_root << ": " << cpp_strerror(r) << dendl;
  }
  return r;
}

// 0 if it is not set.  An error is something else: the remote directory may be
// dirty then.
int PeerReplayer::get_snap_id_attr(const std::string &dir_root,
                                   const std::string &attr, uint64_t *snap_id) {
  *snap_id = 0;
  char val[32];
  int r = ceph_getxattr(m_remote_mount, dir_root.c_str(), attr.c_str(), val,
                        sizeof(val) - 1);
  if (r == -ENODATA || r == 0) {
    return 0;
  }
  if (r < 0) {
    derr << ": failed to fetch '" << attr << "' for dir_root: " << dir_root
         << ": " << cpp_strerror(r) << dendl;
    return r;
  }
  r = parse_number(val, r, snap_id);
  if (r < 0) {
    derr << ": invalid '" << attr << "' for dir_root: " << dir_root << dendl;
  }
  return r;
}

int PeerReplayer::set_snap_id_attr(const std::string &dir_root,
                                   const std::string &attr, uint64_t snap_id) {
  auto snap_id_str{stringify(snap_id)};
  int r = ceph_setxattr(m_remote_mount, dir_root.c_str(), attr.c_str(),
                        snap_id_str.c_str(), snap_id_str.size(), 0);
  if (r < 0) {
    derr << ": error setting '" << attr << "' on dir_root=" << dir_root << ": "
         << cpp_strerror(r) << dendl;
    return r;
  }
  return 0;
}

int PeerReplayer::run_sync_plan(DirRegistry *registry, const SyncPlan &plan) {
  const auto &dir_root = registry->dir_root;
  int r = 0;
  if (should_backoff(registry, &r)) {
    return r;
  }
  r = propagate_snap_deletes(dir_root, plan.snaps_deleted);
  if (r < 0) {
    derr << ": failed to propgate deleted snapshots" << dendl;
    return r;
  }

  r = propagate_snap_renames(dir_root, plan.snaps_renamed);
  if (r < 0) {
    derr << ": failed to propgate renamed snapshots" << dendl;
    return r;
  }

  if (plan.has_snap_to_sync()) {
    dout(0) << ": dir_root=" << dir_root
            << ", cur_snap.first=" << plan.cur_snap.first << ", "
            << "cur_snap.second=" << plan.cur_snap.second
            << ", last_snap.first=" << plan.last_snap.first
            << ", last_snap.second=" << plan.last_snap.second << dendl;
    registry->remote_snap = plan.remote_snap;
    r = _do_sync_snaps(dir_root, plan.cur_snap, plan.last_snap);
  }
  return r;
}

void PeerReplayer::sync_directory(std::string dir_root, SyncPlan plan) {
  // start mirroring snapshots from the last snap-id synchronized
  auto max_snaps = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_max_snapshot_sync_per_cycle");
  DirRegistry *registry;
  {
    std::scoped_lock locker(m_lock);
    registry = m_registered.at(dir_root);
  }

  int r = 0;
  for (uint64_t i = 0; i < max_snaps; ++i) {
    r = run_sync_plan(registry, plan);
    int backoff_r = 0;
    if (r < 0 || !plan.has_snap_to_sync() ||
        should_backoff(registry, &backoff_r)) {
      break;
    }
    {
      std::scoped_lock locker(m_lock);
      _reset_failed_count(dir_root);
      if (!start_syncing) {
        break;
      }
    }
    // go on with the next one, do not wait for the next scan
    plan = SyncPlan();
    r = make_sync_plan(dir_root, plan);
    if (r < 0 || plan.empty()) {
      break;
    }
  }
  unlock_directory(dir_root, registry);

  std::unique_lock locker(m_lock);
  if (r < 0) {
    _inc_failed_count(dir_root);
    m_check_mounts = true;
    if (m_perf_counters) {
      m_perf_counters->inc(l_cephfs_mirror_peer_replayer_snap_sync_failures);
    }
  } else {
    _reset_failed_count(dir_root);
  }
  unregister_directory(dir_root);
  ++nr_replayers;
  m_cond.notify_all();
}

int PeerReplayer::get_candidate_snap(
    const std::string &dir_root,
    std::map<uint64_t, std::string> &local_snap_map,
    std::map<uint64_t, std::string> &remote_snap_map, SnapshotPair &snap_pair) {

  bool remote_diff_base = false;

  std::unique_lock locker(m_lock);
  auto& dir_sync_stat = m_snap_sync_stats.at(dir_root);
  if ((remote_diff_base_upon_start && dir_sync_stat->synced_snap_count == 0) ||
      dir_sync_stat->nr_failures >=
          max_consecutive_failures_before_remote_sync ||
      sync_from_remote) {
    remote_diff_base = true;
  }
  const std::string prefix = snap_prefix;
  locker.unlock();

  int r = 0;
  Snapshot& last_snap = snap_pair.first;
  Snapshot& cur_snap = snap_pair.second;

  last_snap = {"", 0};
  cur_snap = {"", 0};
  uint64_t diff_base = 0;
  uint64_t dirty_snap_id = 0;
  std::map<uint64_t, std::string>::iterator it = local_snap_map.end();

  if (!remote_diff_base) {
    r = get_snap_id_attr(dir_root, "ceph.mirror.diff_base", &diff_base);
    if (r < 0) {
      return r;
    }
    if (diff_base > 0 && !remote_snap_map.empty() &&
        remote_snap_map.rbegin()->first > diff_base) {
      diff_base = remote_snap_map.rbegin()->first;
      r = set_snap_id_attr(dir_root, "ceph.mirror.diff_base", diff_base);
      if (r < 0) {
        return r;
      }
    }
    auto last = remote_snap_map.find(diff_base);
    if (diff_base > 0 && last == remote_snap_map.end()) {
      dout(4) << ": diff_base_snap_id=" << diff_base << " got deleted for "
              << dir_root << dendl;
    }
    if (diff_base > 0 && last != remote_snap_map.end()) {
      r = get_snap_id_attr(dir_root, "ceph.mirror.dirty_snap_id",
                           &dirty_snap_id);
      if (r < 0) {
        return r;
      }
      if (dirty_snap_id == diff_base) {
        dout(4) << ": ceph.mirror.dirty_snap_id is equal to "
                   "ceph.mirror.diff_base for directory="
                << dir_root << dendl;
        r = set_snap_id_attr(dir_root, "ceph.mirror.dirty_snap_id", 0);
        if (r < 0) {
          return r;
        }
        dirty_snap_id = 0;
      }
      if (dirty_snap_id > 0) {
        it = local_snap_map.find(dirty_snap_id);
        if (it != local_snap_map.end()) {
          last_snap = {last->second, last->first};
        }
      } else {
        last_snap = {last->second, last->first};
      }
    }
  }

  if (sync_latest_snapshot) {
    if (!local_snap_map.empty() && it == local_snap_map.end()) {
      it = prev(local_snap_map.end());
      for (;; it--) {
        if (it->second.starts_with(prefix)) {
          break;
        }
        if (it == local_snap_map.begin()) {
          it = local_snap_map.end();
          break;
        }
      }
    }
  } else {
    if (it == local_snap_map.end()) {
      it = remote_snap_map.empty()
               ? local_snap_map.begin()
               : local_snap_map.upper_bound(remote_snap_map.rbegin()->first);
      for (; it != local_snap_map.end(); ++it) {
        if (it->second.starts_with(prefix)) {
          break;
        }
      }
    }
  }

  if (it != local_snap_map.end()) {
    cur_snap = {it->second, it->first};
  } else {
    last_snap = cur_snap = {"", 0};
  }

  if (!remote_snap_map.empty() &&
      cur_snap.second <= remote_snap_map.rbegin()->first) {
    last_snap = cur_snap = {"", 0};
  }

  if (last_snap.second != cur_snap.second) {
    dout(0) << ": dir=" << dir_root << ", diff_base=" << diff_base
            << ", last_snap_id=" << last_snap.second
            << ", dirty_snap_id=" << dirty_snap_id
            << ", cur_snap_id=" << cur_snap.second << dendl;
  }
  else {
    dout(2) << ": dir=" << dir_root << ", diff_base=" << diff_base
            << ", last_snap_id=" << last_snap.second
            << ", dirty_snap_id=" << dirty_snap_id
            << ", cur_snap_id=" << cur_snap.second << dendl;
  }
  return 0;
}

int PeerReplayer::make_sync_plan(const std::string &dir_root, SyncPlan &plan) {
  dout(20) << ": dir_root=" << dir_root << dendl;

  std::map<uint64_t, std::string> local_snap_map;
  std::map<uint64_t, std::string> remote_snap_map;

  int r = build_snap_map(dir_root, &local_snap_map);
  if (r < 0) {
    derr << ": failed to build local snap map" << dendl;
    return r;
  }

  r = build_snap_map(dir_root, &remote_snap_map, true);
  if (r < 0) {
    derr << ": failed to build remote snap map" << dendl;
    return r;
  }

  // infer deleted and renamed snapshots from local and remote
  // snap maps
  auto &snaps_deleted = plan.snaps_deleted;
  auto &snaps_renamed = plan.snaps_renamed;
  for (auto &[primary_snap_id, snap_name] : remote_snap_map) {
    auto it = local_snap_map.find(primary_snap_id);
    if (it == local_snap_map.end()) {
      snaps_deleted.emplace(primary_snap_id, snap_name);
    } else if (it->second != snap_name) {
      snaps_renamed.emplace(primary_snap_id,
                            std::make_pair(snap_name, it->second));
    }
  }

  for (auto& [snap_id, _]: snaps_deleted) {
    auto it = remote_snap_map.find(snap_id);
    if (it != remote_snap_map.end()) {
      remote_snap_map.erase(it);
    }
  }

  for (auto &[snap_id, data] : snaps_renamed) {
    auto it = remote_snap_map.find(snap_id);
    if (it != remote_snap_map.end()) {
      it->second = data.second;
    }
  }

  if (!remote_snap_map.empty()) {
    auto last_synced_snap = remote_snap_map.rbegin();
    set_last_synced_snap(dir_root, last_synced_snap->first,
                         last_synced_snap->second);
  }

  if (!remote_snap_map.empty()) {
    auto newest = remote_snap_map.rbegin();
    plan.remote_snap = {newest->second, newest->first};
  }

  SnapshotPair snap_pair;
  r = get_candidate_snap(dir_root, local_snap_map, remote_snap_map, snap_pair);
  if (r < 0) {
    return r;
  }
  plan.last_snap = snap_pair.first;
  plan.cur_snap = snap_pair.second;
  return 0;
}

int PeerReplayer::_do_sync_snaps(const std::string &dir_root, Snapshot cur_snap,
                                 Snapshot last_snap) {
  int r = 0;
  // not whole seconds, many snapshots take less
  auto now = [] {
    return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
  };
  double start = 0, end = 0, duration = 0;
  if (m_perf_counters) {
    start = now();
    utime_t t;
    t.set_from_double(start);
    m_perf_counters->tset(l_cephfs_mirror_peer_replayer_last_synced_start, t);
  }
  set_current_syncing_snap(dir_root, cur_snap.second, cur_snap.first);
  boost::optional<Snapshot> prev = boost::none;
  if (last_snap.second != 0) {
    prev = last_snap;
  }

  r = set_snap_id_attr(dir_root, "ceph.mirror.diff_base", last_snap.second);
  if (r < 0) {
    return r;
  }

  r = set_snap_id_attr(dir_root, "ceph.mirror.dirty_snap_id", cur_snap.second);
  if (r < 0) {
    return r;
  }
  r = 0;

  bool took_snapshot = false;
  int sync_r = synchronize(dir_root, cur_snap, prev, &took_snapshot);
  if (sync_r < 0) {
    if (!skip_error || !took_snapshot) {
      derr << ": failed to synchronize dir_root=" << dir_root
          << ", snapshot=" << cur_snap.first << dendl;
      clear_current_syncing_snap(dir_root);
      return sync_r;
    } else if (took_snapshot) {
      derr << ": failed to completely synchronize dir_root=" << dir_root
           << ", snapshot=" << cur_snap.first
           << ", but still proceed taking snapshot in remote" << dendl;
    }
  }
  uint64_t sync_bytes = 0;
  if (took_snapshot) {
    std::unique_lock<ceph::mutex> lock(m_lock);
    auto sync_stat = m_snap_sync_stats.at(dir_root);
    sync_bytes = sync_stat->sync_bytes;
    sync_stat->reset_stats(0);
  }
  if (m_perf_counters) {
    m_perf_counters->inc(l_cephfs_mirror_peer_replayer_snaps_synced);
    end = now();
    utime_t t;
    t.set_from_double(end);
    m_perf_counters->tset(l_cephfs_mirror_peer_replayer_last_synced_end, t);
    duration = end - start;
    t.set_from_double(duration);
    m_perf_counters->tinc(l_cephfs_mirror_peer_replayer_avg_sync_time, t);
    m_perf_counters->tset(l_cephfs_mirror_peer_replayer_last_synced_duration,
                          t);
    m_perf_counters->set(l_cephfs_mirror_peer_replayer_last_synced_bytes,
                         sync_bytes);
  }

  set_last_synced_stat(dir_root, cur_snap.second, cur_snap.first, duration,
                       sync_bytes);
  return (sync_r < 0 ? sync_r : r);
}

void PeerReplayer::cleanup_idle_threads(std::unique_lock<ceph::mutex> &locker) {
  ceph_assert(ceph_mutex_is_locked(m_lock));

  // Those that still stop their work come next time, do not wait for them.
  auto busy = std::partition(
      m_deleted_directories.begin(), m_deleted_directories.end(),
      [this](auto &dir) { return !m_registered.count(dir); });
  std::vector<std::string> deleted(m_deleted_directories.begin(), busy);
  m_deleted_directories.erase(m_deleted_directories.begin(), busy);
  if (deleted.empty()) {
    return;
  }

  locker.unlock();

  {
    std::scoped_lock thread_map_locker(thread_map_lock);
    for (auto &dir : deleted) {
      auto it = thread_map.find(dir);
      if (it == thread_map.end()) {
        continue;
      }
      it->second->join();
      thread_map.erase(it);
    }
    dout(0) << ": Idle threads joined" << dendl;
  }
  locker.lock();
}

bool PeerReplayer::has_idle_directory() const {
  return std::any_of(m_directories.begin(), m_directories.end(),
                     [this](auto &dir) { return !m_registered.count(dir); });
}

// Starts a thread if there is something to do for the directory.  m_lock is not
// held while we talk to the clusters.
void PeerReplayer::scan_directory(const std::string &dir_root,
                                  std::unique_lock<ceph::mutex> &locker) {
  locker.unlock();
  {
    // the thread of the last sync is done, the directory is not registered
    std::scoped_lock thread_map_locker(thread_map_lock);
    auto thread_it = thread_map.find(dir_root);
    if (thread_it != thread_map.end()) {
      thread_it->second->join();
      thread_map.erase(thread_it);
    }
  }
  locker.lock();

  // Has it been removed in the meantime?
  auto stat_it = m_snap_sync_stats.find(dir_root);
  if (stat_it == m_snap_sync_stats.end()) {
    return;
  }

  // From here on remove_directory() finds the registry and cancels the sync.
  auto registry = new DirRegistry();
  registry->dir_root = dir_root;
  registry->lock_key = stat_it->second->dir_lock_key;
  m_registered.emplace(dir_root, registry);
  dout(5) << ": dir_root=" << dir_root << " registered" << dendl;
  locker.unlock();

  SyncPlan plan;
  int r = try_lock_directory(dir_root, registry);
  bool busy = r == -EWOULDBLOCK;
  if (r == 0) {
    r = sync_perms(dir_root);
  }
  if (r == 0) {
    r = make_sync_plan(dir_root, plan);
    if (r < 0) {
      derr << ": failed to sync snapshots for dir_root=" << dir_root << dendl;
    }
  }
  bool start_thread = r == 0 && !plan.empty();
  if (!start_thread) {
    unlock_directory(dir_root, registry);
  }

  locker.lock();
  if (start_thread) {
    --nr_replayers;
    locker.unlock();
    {
      std::scoped_lock thread_map_locker(thread_map_lock);
      thread_map[dir_root] = std::make_unique<std::thread>(
          &PeerReplayer::sync_directory, this, dir_root, std::move(plan));
      dout(5) << ": spawning thread for synchronization of directory="
              << dir_root << dendl;
    }
    locker.lock();
    return;
  }

  if (r == 0) {
    dout(20) << ": nothing to synchronize" << dendl;
    _reset_failed_count(dir_root);
  } else if (!busy) {
    _inc_failed_count(dir_root);
    m_check_mounts = true;
    if (m_perf_counters) {
      m_perf_counters->inc(l_cephfs_mirror_peer_replayer_snap_sync_failures);
    }
  }
  unregister_directory(dir_root);
}

void PeerReplayer::run_scan() {
  dout(10) << ": scanning thread started" << dendl;

  std::unique_lock locker(m_lock);
  if (!wait_for_remote(locker)) {
    dout(5) << ": exiting" << dendl;
    return;
  }

  monotime last_scan = clock::zero();
  std::string next_dir = ""; // the one to go on with

  auto work_to_do = [this] {
    return start_syncing && nr_replayers > 0 && has_idle_directory();
  };

  while (true) {
    m_cond.wait(locker, [&] {
      return is_stopping() || m_check_mounts || work_to_do();
    });
    if (is_stopping()) {
      dout(5) << ": exiting" << dendl;
      break;
    }
    if (m_check_mounts && !check_mounts(locker)) {
      dout(5) << ": exiting as client is blocklisted, or on shutdown" << dendl;
      break;
    }
    cleanup_idle_threads(locker);

    auto scan_interval = g_ceph_context->_conf.get_val<uint64_t>(
      "cephfs_mirror_directory_scan_interval");
    auto retry_interval = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_retry_failed_directories_interval");

    m_cond.wait_until(locker, last_scan + std::chrono::seconds(scan_interval),
                      [this] { return is_stopping(); });
    if (is_stopping()) {
      dout(5) << ": exiting" << dendl;
      break;
    }
    if (m_fs_mirror->is_blocklisted()) {
      dout(5) << ": exiting as client is blocklisted" << dendl;
      break;
    }
    if (!work_to_do()) {
      last_scan = clock::now();
      continue;
    }

    // Directories can come and go while we talk to the clusters.  So go through a
    // copy of the list, starting where the last scan has ended.
    auto dirs = m_directories;
    auto start = std::find(dirs.begin(), dirs.end(), next_dir);
    if (start != dirs.end()) {
      std::rotate(dirs.begin(), start, dirs.end());
    }
    dout(2) << ": start_syncing=" << start_syncing
            << ", nr_replayers=" << nr_replayers
            << ", total_directories=" << m_directories.size()
            << ", registered_directories=" << m_registered.size()
            << ", next_dir=" << dirs.front() << dendl;

    next_dir = "";
    for (auto &dir : dirs) {
      if (is_stopping() || !start_syncing || nr_replayers <= 0) {
        next_dir = dir;
        break;
      }
      auto it = m_snap_sync_stats.find(dir);
      if (it == m_snap_sync_stats.end() || m_registered.count(dir)) {
        continue;
      }
      auto &sync_stat = it->second;
      if (sync_stat->failed) {
        std::chrono::duration<double> d =
            clock::now() - *sync_stat->last_failed;
        if (d.count() < retry_interval) {
          continue;
        }
      }
      scan_directory(dir, locker);
    }
    last_scan = clock::now();
  }
}

void PeerReplayer::peer_status(Formatter *f) {
  std::scoped_lock locker(m_lock);
  f->open_object_section("stats");
  for (auto &[dir_root, sync_stat] : m_snap_sync_stats) {
    f->open_object_section(dir_root);
    sync_stat->dump_stats(f);
    if (!sync_stat->failed && sync_stat->current_syncing_snap) {
      auto it = m_registered.find(dir_root);
      if (it != m_registered.end() && it->second->sync_pool) {
        it->second->sync_pool->dump_stats(f);
      }
    }
    f->close_section(); // dir_root
  }
  file_mirror_pool.dump_stats(f);
  f->close_section(); // stats
}

void PeerReplayer::reopen_logs() {
  std::scoped_lock locker(m_lock);

  if (m_remote_cluster) {
    reinterpret_cast<CephContext *>(m_remote_cluster->cct())->reopen_logs();
  }
}

} // namespace mirror
} // namespace cephfs