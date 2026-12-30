// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab

#include "common/debug.h"
#include "Utils.h"

#include "FileMirrorPool.h"
#include "PeerReplayer.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_cephfs_mirror
#undef dout_prefix
#define dout_prefix *_dout << "cephfs::mirror::FileMirrorPool " << __func__

namespace cephfs {
namespace mirror {

std::string FileMirrorPool::FileWorker::state_name[] = {
    "LOCKCONTEST",     "IDLE",
    "CONSUME",         "EXECUTE",
    "BACKOFF_CHECK1",  "BACKOFF_CHECK2",
    "FILE_OPEN_LOCAL", "FILE_OPEN_REMOTE",
    "FILE_READ",       "FILE_WRITE",
    "FILE_FTRUNC",     "FILE_FSYNC",
    "FREE_BUFFER",     "FILE_CLOSE_REMOTE",
    "FILE_CLOSE_LOCAL"};

FileMirrorPool::FileMirrorPool(int num_threads)
    : num_threads(num_threads), sync_count(0), active(false) {
  g_conf().add_observer(this);
  qlimit =
      g_ceph_context->_conf.get_val<uint64_t>("cephfs_mirror_file_queue_size");
}

FileMirrorPool::~FileMirrorPool() {
  g_conf().remove_observer(this);
  for (auto &file_worker : file_workers) {
    delete file_worker;
  }
  for (auto &sync_queue : sync_queues) {
    delete sync_queue;
  }
}

void FileMirrorPool::activate() {
  {
    std::scoped_lock lock(mtx);
    active = true;
    file_workers = std::vector<FileWorker *>(num_threads);
    for (int i = 0; i < num_threads; ++i) {
      file_workers[i] = new FileWorker();
      file_workers[i]->activate();
    }
    worker_count = num_threads;
  }
  for (int i = 0; i < num_threads; ++i) {
    file_workers[i]->worker =
        std::thread(&FileMirrorPool::run, this, file_workers[i]);
  }
  dout(0) << ": " << num_threads << " number of threads are activated" << dendl;
}

void FileMirrorPool::deactivate() {
  {
    std::scoped_lock lock(mtx);
    if (!active) {
      return;
    }
    active = false;
    for (auto &file_worker : file_workers) {
      file_worker->deactivate();
    }
  }
  drain_queue();

  for (auto &file_worker : file_workers) {
    file_worker->join();
  }
}

void FileMirrorPool::deactivate_queue(int sync_idx) {
  std::scoped_lock lock(mtx);
  ceph_assert(sync_idx >= 0 && sync_idx < sync_queues.size());
  auto sq = sync_queues[sync_idx];
  sq->active = false;
  sq->drain_queue();
  pick_cv.notify_all();
}

void FileMirrorPool::drain_queue(int idx) {
  {
    std::scoped_lock lock(mtx);
    if (idx == -1) {
      for (int i = 0; i < sync_queues.size(); ++i) {
        sync_queues[i]->drain_queue();
      }
    } else if (idx >= 0 && idx < sync_queues.size()){
      sync_queues[idx]->drain_queue();
    }
  }
  pick_cv.notify_all();
}

void FileMirrorPool::run(FileWorker *file_worker) {
  int sync_idx = -1;
  FileSyncMechanism *task;
  SyncQueue *sq = nullptr;
  LocalSyncStat local_stat;
  bool sq_active = true;
  bool mirror_active = true;
  bool found_task = false;
  while (true) {
    file_worker->state = FileWorker::ThreadState::LOCKCONTEST;
    {
      std::unique_lock<std::mutex> lock(mtx);
      if (sq && found_task) {
        sq->dec_in_flight();
      }
      file_worker->state = FileWorker::ThreadState::IDLE;
      pick_cv.wait(lock, [this, file_worker] {
        return (file_worker->stop_called || !sync_ring.empty());
      });
      file_worker->state = FileWorker::ThreadState::CONSUME;
      if (file_worker->stop_called) {
        file_worker->force_deactivate();
        return;
      }
      sync_idx = sync_ring.front();
      sync_ring.pop();
      ceph_assert(sync_idx < sync_queues.size());
      sq = sync_queues[sync_idx];

      if (sq->sync_queue.empty()) {
        found_task = false;
        continue;
      }

      task = sq->sync_queue.front();
      file_worker->current_syncing_file.file_name = task->get_file_name();
      file_worker->current_syncing_file.peer_uid = task->get_peer_uid();
      file_worker->current_syncing_file.file_size = task->get_file_size();
      sq->sync_queue.pop();
      --queued_files;
      if (sq->sync_stat) {
        sq->sync_stat->current_stat.files_data_synced++;
        sq->sync_stat->current_stat.file_bytes_synced +=
            file_worker->current_syncing_file.file_size;
      }
      if (!sq->sync_queue.empty()) {
        sync_ring.emplace(sync_idx);
      }
      file_worker->state = FileWorker::ThreadState::EXECUTE;
      file_worker->file_transferred++;
      file_worker->bytes_synced = 0;
      task->set_worker_ref(file_worker);
      if (sq->sync_queue.size() < qlimit) {
        sq->give_cv.notify_one();
      }
      sq_active = sq->active;
      mirror_active = active;
      found_task = true;
    }
    task->local_stat = &local_stat;
    task->complete((sq_active && mirror_active) ? sq->get_low_level() : -1);
    // the file is still in flight, so nobody else touches the pointer
    if (sq->sync_stat) {
      local_stat.flush(sq->sync_stat->current_stat);
    }
  }
}

void FileMirrorPool::sync_file_data(FileSyncMechanism *task, int sync_idx) {
  {
    std::unique_lock<std::mutex> lock(mtx);
    auto sq = sync_queues[sync_idx];
    if (sq->sync_stat) {
      sq->sync_stat->current_stat.files_in_flight++;
    }
    sq->give_cv.wait(lock, [this, &sq] {
      return (!active || !sq->active || sq->sync_queue.size() < qlimit);
    });
    if (!active || !sq->active) {
      task->complete(-1);
      sq->dec_in_flight();
      sq->give_cv.notify_all();
      return;
    }
    if (sq->sync_queue.empty()) {
      sync_ring.emplace(sync_idx);
    }
    sq->sync_queue.emplace(task);
    ++queued_files;
  }
  pick_cv.notify_one();
}

void FileMirrorPool::sync_file_data(std::queue<FileSyncMechanism *> *batch,
                                    int sync_idx) {
  bool single = batch->size() == 1;
  {
    std::unique_lock<std::mutex> lock(mtx);
    auto sq = sync_queues[sync_idx];
    if (sq->sync_stat) {
      sq->sync_stat->current_stat.files_in_flight += batch->size();
    }
    sq->give_cv.wait(lock, [this, &sq] {
      return (!active || !sq->active || sq->sync_queue.size() < qlimit);
    });
    if (!active || !sq->active) {
      while (!batch->empty()) {
        auto task = batch->front();
        task->complete(-1);
        sq->dec_in_flight();
        batch->pop();
      }
      sq->give_cv.notify_all();
      return;
    }
    if (sq->sync_queue.empty() && !batch->empty()) {
      sync_ring.emplace(sync_idx);
    }
    queued_files += batch->size();
    while (!batch->empty()) {
      auto task = batch->front();
      sq->sync_queue.emplace(task);
      batch->pop();
    }
  }
  if (single) {
    pick_cv.notify_one();
  } else {
    pick_cv.notify_all();
  }
}

int FileMirrorPool::sync_start(const std::string &dir_root,
                               const std::shared_ptr<SnapSyncStat> &sync_stat,
                               bool low_level) {
  std::scoped_lock lock(mtx);
  int sync_idx = 0;
  if (!unassigned_sync_ids.empty()) {
    sync_idx = unassigned_sync_ids.back();
    delete sync_queues[sync_idx];
    sync_queues[sync_idx] = nullptr;
    sync_queues[sync_idx] = new SyncQueue(dir_root, sync_stat, &queued_files);
    sync_queues[sync_idx]->set_low_level(low_level);
    unassigned_sync_ids.pop_back();
  } else {
    sync_idx = sync_count++;
    sync_queues.emplace_back(new SyncQueue(dir_root, sync_stat, &queued_files));
    sync_queues.back()->set_low_level(low_level);
  }
  return sync_idx;
}

void FileMirrorPool::sync_cleanup(int sync_idx) {
  std::scoped_lock lock(mtx);
  ceph_assert(sync_idx >= 0 && sync_idx < sync_queues.size());
  sync_queues[sync_idx]->drain_queue();
  sync_queues[sync_idx]->sync_stat = nullptr;
  unassigned_sync_ids.push_back(sync_idx);
}

void FileMirrorPool::sync_finish(int sync_idx, const std::string &dir_root) {
  std::unique_lock<std::mutex> lock(mtx);
  ceph_assert(sync_idx >= 0 && sync_idx < sync_queues.size());
  auto sq = sync_queues[sync_idx];
  ceph_assert(sq->dir_root == dir_root);
  sq->done = true;
  pick_cv.notify_all();
  if (sq->sync_stat && sq->sync_stat->current_stat.files_in_flight == 0) {
    sq->sync_finish_cond->complete(0);
  }
  else {
    lock.unlock();
    sq->sync_finish_cond->wait();
  }
}

void FileMirrorPool::update_state(int thread_count) {
  std::vector<FileWorker *> finished;
  {
    std::scoped_lock lock(mtx);
    if (!active || thread_count == num_threads) {
      return;
    }
    dout(0) << ": updating number of threads in file mirror threadpool from "
            << num_threads << " to " << thread_count << dendl;
    // A thread that has to stop finishes its file first.  Until then it stays at
    // the end of the list, and works on if it is needed again.
    while (num_threads > thread_count) {
      file_workers[--num_threads]->deactivate();
    }
    for (auto it = file_workers.begin() + num_threads;
         it != file_workers.end();) {
      if ((*it)->active) {
        ++it;
      } else {
        finished.push_back(*it);
        it = file_workers.erase(it);
      }
    }
    while (num_threads < thread_count) {
      if (num_threads == (int)file_workers.size()) {
        auto file_worker = new FileWorker();
        file_worker->activate();
        file_worker->worker =
            std::thread(&FileMirrorPool::run, this, file_worker);
        file_workers.push_back(file_worker);
      } else {
        file_workers[num_threads]->activate();
      }
      ++num_threads;
    }
    worker_count = num_threads;
  }
  pick_cv.notify_all();
  for (auto &file_worker : finished) {
    file_worker->join();
    delete file_worker;
  }
}

void FileMirrorPool::handle_conf_change(const ConfigProxy &conf,
                                      const std::set<std::string> &changed) {
  std::scoped_lock lock(config_mutex);
  if (changed.count("cephfs_mirror_file_sync_thread")) {
    update_state(g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_file_sync_thread"));
  }
  if (changed.count("cephfs_mirror_file_queue_size")) {
    std::scoped_lock lock(mtx);
    qlimit = g_ceph_context->_conf.get_val<uint64_t>(
        "cephfs_mirror_file_queue_size");
  }
  dout(0) << ": cephfs_mirror_file_sync_thread=" << num_threads
          << ", cephfs_mirror_file_queue_size=" << qlimit << dendl;
}

const char **FileMirrorPool::get_tracked_conf_keys() const {
  static const char *KEYS[] = {"cephfs_mirror_file_sync_thread",
                               "cephfs_mirror_file_queue_size", NULL};
  return KEYS;
}

FileMirrorPool::SyncQueue::SyncQueue(
    const std::string &dir_root, const std::shared_ptr<SnapSyncStat> &sync_stat,
    std::atomic<int64_t> *queued_files)
    : dir_root(dir_root), sync_stat(sync_stat), queued_files(queued_files) {
  sync_finish_cond = std::make_unique<C_SaferCond>();
  done = false;
  active = true;
}

void FileMirrorPool::SyncQueue::dec_in_flight() {
  if (sync_stat) {
    sync_stat->current_stat.files_in_flight--;
    if (done && sync_queue.empty() &&
        sync_stat->current_stat.files_in_flight == 0) {
      sync_finish_cond->complete(0);
    }
  }
}

void FileMirrorPool::SyncQueue::drain_queue() {
  while (!sync_queue.empty()) {
    auto &task = sync_queue.front();
    task->complete(-1);
    sync_queue.pop();
    --*queued_files;
    dec_in_flight();
  }
  give_cv.notify_all();
}

void FileMirrorPool::dump_stats(Formatter *f) {
  std::scoped_lock lock(mtx);
  f->open_object_section("file_mirror_pool");
  for (int i = 0; i < num_threads; ++i) {
    f->open_object_section(std::to_string(i));
    file_workers[i]->dump(f);
    f->close_section();
  }
  f->close_section();
}

} // namespace mirror
} // namespace cephfs