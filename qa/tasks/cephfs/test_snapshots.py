import errno
import json
import logging
import os
import signal
import time
from io import StringIO
from textwrap import dedent
from tasks.cephfs.cephfs_test_case import CephFSTestCase
from tasks.cephfs.fuse_mount import FuseMount
from teuthology.orchestra.run import Raw
from teuthology.exceptions import CommandFailedError

log = logging.getLogger(__name__)

MDS_RESTART_GRACE = 60

class TestSnapshots(CephFSTestCase):
    MDSS_REQUIRED = 3
    LOAD_SETTINGS = ["mds_max_snaps_per_dir"]

    def _check_subtree(self, rank, path, status=None):
        got_subtrees = self.fs.rank_asok(["get", "subtrees"], rank=rank, status=status)
        for s in got_subtrees:
            if s['dir']['path'] == path and s['auth_first'] == rank:
                return True
        return False

    def _get_snapclient_dump(self, rank=0, status=None):
        return self.fs.rank_asok(["dump", "snaps"], rank=rank, status=status)

    def _get_snapserver_dump(self, rank=0, status=None):
        return self.fs.rank_asok(["dump", "snaps", "--server"], rank=rank, status=status)

    def _get_last_created_snap(self, rank=0, status=None):
        return int(self._get_snapserver_dump(rank,status=status)["last_created"])

    def _get_last_destroyed_snap(self, rank=0, status=None):
        return int(self._get_snapserver_dump(rank,status=status)["last_destroyed"])

    def _get_pending_snap_update(self, rank=0, status=None):
        return self._get_snapserver_dump(rank,status=status)["pending_update"]

    def _get_pending_snap_destroy(self, rank=0, status=None):
        return self._get_snapserver_dump(rank,status=status)["pending_destroy"]

    def test_allow_new_snaps_config(self):
        """
        Check whether 'allow_new_snaps' setting works
        """
        self.mount_a.run_shell(["mkdir", "test-allow-snaps"])

        self.fs.set_allow_new_snaps(False);
        try:
            self.mount_a.run_shell(["mkdir", "test-allow-snaps/.snap/snap00"])
        except CommandFailedError as ce:
            self.assertEqual(ce.exitstatus, errno.EPERM, "expected EPERM")
        else:
            self.fail("expected snap creatiion to fail")

        self.fs.set_allow_new_snaps(True);
        self.mount_a.run_shell(["mkdir", "test-allow-snaps/.snap/snap00"])
        self.mount_a.run_shell(["rmdir", "test-allow-snaps/.snap/snap00"])
        self.mount_a.run_shell(["rmdir", "test-allow-snaps"])

    def test_kill_mdstable(self):
        """
        check snaptable transcation
        """
        self.fs.set_allow_new_snaps(True);
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        # setup subtrees
        self.mount_a.run_shell(["mkdir", "-p", "d1/dir"])
        self.mount_a.setfattr("d1", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d1", 1)], rank=1, path="/d1")

        last_created = self._get_last_created_snap(rank=0,status=status)

        # mds_kill_mdstable_at:
        #  1: MDSTableServer::handle_prepare
        #  2: MDSTableServer::_prepare_logged
        #  5: MDSTableServer::handle_commit
        #  6: MDSTableServer::_commit_logged
        for i in [1,2,5,6]:
            log.info("testing snapserver mds_kill_mdstable_at={0}".format(i))

            status = self.fs.status()
            rank0 = self.fs.get_rank(rank=0, status=status)
            self.fs.rank_freeze(True, rank=0)
            self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "{0}".format(i)], rank=0, status=status)
            proc = self.mount_a.run_shell(["mkdir", "d1/dir/.snap/s1{0}".format(i)], wait=False)
            self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=0), timeout=self.fs.beacon_timeout);
            self.delete_mds_coredump(rank0['name']);

            self.fs.rank_fail(rank=0)
            self.fs.mds_restart(rank0['name'])
            self.wait_for_daemon_start([rank0['name']])
            status = self.fs.wait_for_daemons()

            proc.wait()
            last_created += 1
            self.wait_until_true(lambda: self._get_last_created_snap(rank=0) == last_created, timeout=30)

        self.set_conf("mds", "mds_reconnect_timeout", "5")

        self.mount_a.run_shell(["rmdir", Raw("d1/dir/.snap/*")])

        # set mds_kill_mdstable_at, also kill snapclient
        for i in [2,5,6]:
            log.info("testing snapserver mds_kill_mdstable_at={0}, also kill snapclient".format(i))
            status = self.fs.status()
            last_created = self._get_last_created_snap(rank=0, status=status)

            rank0 = self.fs.get_rank(rank=0, status=status)
            rank1 = self.fs.get_rank(rank=1, status=status)
            self.fs.rank_freeze(True, rank=0) # prevent failover...
            self.fs.rank_freeze(True, rank=1) # prevent failover...
            self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "{0}".format(i)], rank=0, status=status)
            proc = self.mount_a.run_shell(["mkdir", "d1/dir/.snap/s2{0}".format(i)], wait=False)
            self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=0), timeout=self.fs.beacon_timeout);
            self.delete_mds_coredump(rank0['name']);

            self.fs.rank_signal(signal.SIGKILL, rank=1)

            self.mount_a.suspend_netns()

            self.fs.rank_fail(rank=0)
            self.fs.mds_restart(rank0['name'])
            self.wait_for_daemon_start([rank0['name']])

            self.fs.wait_for_state('up:resolve', rank=0, timeout=MDS_RESTART_GRACE)
            if i in [2,5]:
                self.assertEqual(len(self._get_pending_snap_update(rank=0)), 1)
            elif i == 6:
                self.assertEqual(len(self._get_pending_snap_update(rank=0)), 0)
                self.assertGreater(self._get_last_created_snap(rank=0), last_created)

            self.fs.rank_fail(rank=1)
            self.fs.mds_restart(rank1['name'])
            self.wait_for_daemon_start([rank1['name']])
            self.fs.wait_for_state('up:active', rank=0, timeout=MDS_RESTART_GRACE)

            if i in [2,5]:
                self.wait_until_true(lambda: len(self._get_pending_snap_update(rank=0)) == 0, timeout=30)
                if i == 2:
                    self.assertEqual(self._get_last_created_snap(rank=0), last_created)
                else:
                    self.assertGreater(self._get_last_created_snap(rank=0), last_created)

            self.mount_a.resume_netns()
            try:
                proc.wait()
            except CommandFailedError:
                pass
            self.mount_a.remount()
            self.fs.flush()

        self.mount_a.run_shell(["rmdir", Raw("d1/dir/.snap/*")])

        # mds_kill_mdstable_at:
        #  3: MDSTableClient::handle_request (got agree)
        #  4: MDSTableClient::commit
        #  7: MDSTableClient::handle_request (got ack)
        for i in [3,4,7]:
            log.info("testing snapclient mds_kill_mdstable_at={0}".format(i))
            last_created = self._get_last_created_snap(rank=0)

            status = self.fs.status()
            rank1 = self.fs.get_rank(rank=1, status=status)
            self.fs.rank_freeze(True, rank=1) # prevent failover...
            self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "{0}".format(i)], rank=1, status=status)
            proc = self.mount_a.run_shell(["mkdir", "d1/dir/.snap/s3{0}".format(i)], wait=False)
            self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=1), timeout=self.fs.beacon_timeout);
            self.delete_mds_coredump(rank1['name']);

            self.mount_a.suspend_netns()

            if i in [3,4]:
                self.assertEqual(len(self._get_pending_snap_update(rank=0)), 1)
            elif i == 7:
                self.assertEqual(len(self._get_pending_snap_update(rank=0)), 0)
                self.assertGreater(self._get_last_created_snap(rank=0), last_created)

            self.fs.rank_fail(rank=1)
            self.fs.mds_restart(rank1['name'])
            self.wait_for_daemon_start([rank1['name']])
            status = self.fs.wait_for_daemons(timeout=MDS_RESTART_GRACE)

            if i in [3,4]:
                self.wait_until_true(lambda: len(self._get_pending_snap_update(rank=0)) == 0, timeout=30)
                if i == 3:
                    self.assertEqual(self._get_last_created_snap(rank=0), last_created)
                else:
                    self.assertGreater(self._get_last_created_snap(rank=0), last_created)

            self.mount_a.resume_netns()
            try:
                proc.wait()
            except CommandFailedError:
                pass
            self.mount_a.remount()
            self.fs.flush()

        self.mount_a.run_shell(["rmdir", Raw("d1/dir/.snap/*")])

        # mds_kill_mdstable_at:
        #  3: MDSTableClient::handle_request (got agree)
        #  8: MDSTableServer::handle_rollback
        log.info("testing snapclient mds_kill_mdstable_at=3, snapserver mds_kill_mdstable_at=8")
        last_created = self._get_last_created_snap(rank=0)

        status = self.fs.status()
        rank0 = self.fs.get_rank(rank=0, status=status)
        rank1 = self.fs.get_rank(rank=1, status=status)
        self.fs.rank_freeze(True, rank=0)
        self.fs.rank_freeze(True, rank=1)
        self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "8"], rank=0, status=status)
        self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "3"], rank=1, status=status)
        proc = self.mount_a.run_shell(["mkdir", "d1/dir/.snap/s4"], wait=False)
        self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=1), timeout=self.fs.beacon_timeout);
        self.delete_mds_coredump(rank1['name']);

        self.mount_a.suspend_netns()

        self.assertEqual(len(self._get_pending_snap_update(rank=0)), 1)

        self.fs.rank_fail(rank=1)
        self.fs.mds_restart(rank1['name'])
        self.wait_for_daemon_start([rank1['name']])

        # rollback triggers assertion
        self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=0), timeout=self.fs.beacon_timeout);
        self.delete_mds_coredump(rank0['name']);
        self.fs.rank_fail(rank=0)
        self.fs.mds_restart(rank0['name'])
        self.wait_for_daemon_start([rank0['name']])
        self.fs.wait_for_state('up:active', rank=0, timeout=MDS_RESTART_GRACE)

        # mds.1 should re-send rollback message
        self.wait_until_true(lambda: len(self._get_pending_snap_update(rank=0)) == 0, timeout=30)
        self.assertEqual(self._get_last_created_snap(rank=0), last_created)

        self.mount_a.resume_netns()
        try:
            proc.wait()
        except CommandFailedError:
            pass
        self.mount_a.remount()
        self.fs.flush()

    def test_snapclient_cache(self):
        """
        check if snapclient cache gets synced properly
        """
        self.fs.set_allow_new_snaps(True);
        self.fs.set_max_mds(3)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(["mkdir", "-p", "d0/d1/dir"])
        self.mount_a.run_shell(["mkdir", "-p", "d0/d2/dir"])
        self.mount_a.setfattr("d0", "ceph.dir.pin", "0")
        self.mount_a.setfattr("d0/d1", "ceph.dir.pin", "1")
        self.mount_a.setfattr("d0/d2", "ceph.dir.pin", "2")
        self._wait_subtrees([("/d0", 0), ("/d0/d1", 1), ("/d0/d2", 2)], rank="all", status=status, path="/d0")

        def _check_snapclient_cache(snaps_dump, cache_dump=None, rank=0):
            if cache_dump is None:
                cache_dump = self._get_snapclient_dump(rank=rank)
            for key, value in cache_dump.items():
                if value != snaps_dump[key]:
                    return False
            return True;

        # sync after mksnap
        last_created = self._get_last_created_snap(rank=0)
        self.mount_a.run_shell(["mkdir", "d0/d1/dir/.snap/s1", "d0/d1/dir/.snap/s2"])
        self.wait_until_true(lambda: len(self._get_pending_snap_update(rank=0)) == 0, timeout=30)
        self.assertGreater(self._get_last_created_snap(rank=0), last_created)

        snaps_dump = self._get_snapserver_dump(rank=0)
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=0));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=1));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=2));

        # sync after rmsnap
        last_destroyed = self._get_last_destroyed_snap(rank=0)
        self.mount_a.run_shell(["rmdir", "d0/d1/dir/.snap/s1"])
        self.wait_until_true(lambda: len(self._get_pending_snap_destroy(rank=0)) == 0, timeout=30)
        self.assertGreater(self._get_last_destroyed_snap(rank=0), last_destroyed)

        snaps_dump = self._get_snapserver_dump(rank=0)
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=0));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=1));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=2));

        # sync during mds recovers
        self.fs.rank_fail(rank=2)
        status = self.fs.wait_for_daemons(timeout=MDS_RESTART_GRACE)
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=2));

        self.fs.rank_fail(rank=0)
        self.fs.rank_fail(rank=1)
        status = self.fs.wait_for_daemons()
        self.fs.wait_for_state('up:active', rank=0, timeout=MDS_RESTART_GRACE)
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=0));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=1));
        self.assertTrue(_check_snapclient_cache(snaps_dump, rank=2));

        # kill at MDSTableClient::handle_notify_prep
        status = self.fs.status()
        rank2 = self.fs.get_rank(rank=2, status=status)
        self.fs.rank_freeze(True, rank=2)
        self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "9"], rank=2, status=status)
        proc = self.mount_a.run_shell(["mkdir", "d0/d1/dir/.snap/s3"], wait=False)
        self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=2), timeout=self.fs.beacon_timeout);
        self.delete_mds_coredump(rank2['name']);

        # mksnap should wait for notify ack from mds.2
        self.assertFalse(proc.finished);

        # mksnap should proceed after mds.2 fails
        self.fs.rank_fail(rank=2)
        self.wait_until_true(lambda: proc.finished, timeout=30);

        self.fs.mds_restart(rank2['name'])
        self.wait_for_daemon_start([rank2['name']])
        status = self.fs.wait_for_daemons(timeout=MDS_RESTART_GRACE)

        self.mount_a.run_shell(["rmdir", Raw("d0/d1/dir/.snap/*")])

        # kill at MDSTableClient::commit
        # the recovering mds should sync all mds' cache when it enters resolve stage
        self.set_conf("mds", "mds_reconnect_timeout", "5")
        for i in range(1, 4):
            status = self.fs.status()
            rank2 = self.fs.get_rank(rank=2, status=status)
            self.fs.rank_freeze(True, rank=2)
            self.fs.rank_asok(['config', 'set', "mds_kill_mdstable_at", "4"], rank=2, status=status)
            last_created = self._get_last_created_snap(rank=0)
            proc = self.mount_a.run_shell(["mkdir", "d0/d2/dir/.snap/s{0}".format(i)], wait=False)
            self.wait_until_true(lambda: "laggy_since" in self.fs.get_rank(rank=2), timeout=self.fs.beacon_timeout);
            self.delete_mds_coredump(rank2['name']);

            self.mount_a.suspend_netns()

            self.assertEqual(len(self._get_pending_snap_update(rank=0)), 1)

            if i in [2,4]:
                self.fs.rank_fail(rank=0)
            if i in [3,4]:
                self.fs.rank_fail(rank=1)

            self.fs.rank_fail(rank=2)
            self.fs.mds_restart(rank2['name'])
            self.wait_for_daemon_start([rank2['name']])
            status = self.fs.wait_for_daemons(timeout=MDS_RESTART_GRACE)

            rank0_cache = self._get_snapclient_dump(rank=0)
            rank1_cache = self._get_snapclient_dump(rank=1)
            rank2_cache = self._get_snapclient_dump(rank=2)

            self.assertGreater(int(rank0_cache["last_created"]), last_created)
            self.assertEqual(rank0_cache, rank1_cache);
            self.assertEqual(rank0_cache, rank2_cache);

            self.wait_until_true(lambda: len(self._get_pending_snap_update(rank=0)) == 0, timeout=30)

            snaps_dump = self._get_snapserver_dump(rank=0)
            self.assertEqual(snaps_dump["last_created"], rank0_cache["last_created"])
            self.assertTrue(_check_snapclient_cache(snaps_dump, cache_dump=rank0_cache));

            self.mount_a.resume_netns()
            try:
                proc.wait()
            except CommandFailedError:
                pass
            self.mount_a.remount()
            self.fs.flush()

        self.mount_a.run_shell(["rmdir", Raw("d0/d2/dir/.snap/*")])

    def test_snapshot_check_access(self):
        """
        """

        self.mount_a.run_shell_payload("mkdir -p dir1/dir2")
        self.mount_a.umount_wait(require_clean=True)

        newid = 'foo'
        keyring = self.fs.authorize(newid, ('/dir1', 'rws'))
        keyring_path = self.mount_a.client_remote.mktemp(data=keyring)
        self.mount_a.remount(client_id=newid, client_keyring_path=keyring_path, cephfs_mntpt='/dir1')

        self.mount_a.run_shell_payload("pushd dir2; dd if=/dev/urandom of=file bs=4k count=1;")
        self.mount_a.run_shell_payload("mkdir .snap/one")
        self.mount_a.run_shell_payload("rm -rf dir2")
        # ???
        # Session check_access path ~mds0/stray3/10000000001/file
        # 2024-07-04T02:05:07.884+0000 7f319ce86640 20 Session check_access: [inode 0x10000000002 [2,2] ~mds0/stray2/10000000001/file ...] caller_uid=1141 caller_gid=1141 caller_gid_list=[1000,1141]
        # 2024-07-04T02:05:07.884+0000 7f319ce86640 20 Session check_access path ~mds0/stray2/10000000001/file
        # should be
        # 2024-07-04T02:11:26.990+0000 7f6b14e71640 20 Session check_access: [inode 0x10000000002 [2,2] ~mds0/stray2/10000000001/file ...] caller_uid=1141 caller_gid=1141 caller_gid_list=[1000,1141]
        # 2024-07-04T02:11:26.990+0000 7f6b14e71640 20 Session check_access stray_prior_path /dir1/dir2
        # 2024-07-04T02:11:26.990+0000 7f6b14e71640 10 MDSAuthCap is_capable inode(path /dir1/dir2 owner 1141:1141 mode 0100644) by caller 1141:1141 mask 1 new 0:0 cap: MDSAuthCaps[allow rws fsname=cephfs path="/dir1"]
        self.mount_a.run_shell_payload("stat .snap/one/dir2/file")


    def test_multimds_mksnap(self):
        """
        check if snapshot takes effect across authority subtrees
        """
        self.fs.set_allow_new_snaps(True);
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(["mkdir", "-p", "d0/d1/empty"])
        self.mount_a.setfattr("d0", "ceph.dir.pin", "0")
        self.mount_a.setfattr("d0/d1", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d0", 0), ("/d0/d1", 1)], rank="all", status=status, path="/d0")

        self.mount_a.write_test_pattern("d0/d1/file_a", 8 * 1024 * 1024)
        self.mount_a.run_shell(["mkdir", "d0/.snap/s1"])
        self.mount_a.run_shell(["rm", "-f", "d0/d1/file_a"])
        self.mount_a.validate_test_pattern("d0/.snap/s1/d1/file_a", 8 * 1024 * 1024)

        self.mount_a.run_shell(["rmdir", "d0/.snap/s1"])
        self.mount_a.run_shell(["rm", "-rf", "d0"])

    def _test_cap_flush_before_snap_update(self, snap_rank, nsnaps):
        """
        Take snaps on a dir whose inode rank <snap_rank> is auth for (so that
        rank handles the mksnap), and right after each snap grow files in a
        subdir pinned to rank 1, with messages between MDSs delayed on rank 1.
        Check that no rank aborted, and from a fresh mount that every file in
        every snap has the size it had when the snap was taken.
        """
        nfiles = 32
        chunk = 4096
        max_mds = max(2, snap_rank + 1)

        # The delay queue is set up when a connection is established, so
        # ms_inject_delay_type has to be in place before rank 1 talks to the
        # other ranks. Messages are only delayed once the probability is
        # raised.
        for mds_id in self.mds_cluster.mds_ids:
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_type', 'mds'],
                             mds_id=mds_id)
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_max', '6'],
                             mds_id=mds_id)

        self.fs.set_allow_new_snaps(True)
        self.fs.set_max_mds(max_mds)
        status = self.fs.wait_for_daemons()

        # The inode of the snapped dir d0/d1 lives in d0's dirfrag, so pinning
        # d0 makes <snap_rank> its auth. An empty directory is never
        # exported, so create the files first.
        snapdir = "d0/d1"
        self.mount_a.run_shell(["mkdir", "-p", f"{snapdir}/d2"])
        self.mount_a.run_shell_payload(f"touch {snapdir}/d2/f{{0..{nfiles - 1}}}")

        # The first snap on the dir splits a new realm off the root realm. A
        # rank sends the split only for the inodes it has caps for, so the
        # client moves an inode into the new realm only once the rank holding
        # its caps has handled the snap update. Until then its writes still
        # go into the snap (snapshots are asynchronous), and the sizes checked
        # below would not hold. Take this snap before anything is pinned,
        # while rank 0 holds all the caps: the client then has the split
        # before the mkdir returns, and the realm moves with the inodes when
        # they are exported.
        self.mount_a.run_shell(["mkdir", f"{snapdir}/.snap/s0"])

        self.mount_a.setfattr("d0", "ceph.dir.pin", str(snap_rank))
        self.mount_a.setfattr(f"{snapdir}/d2", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d0", snap_rank), (f"/{snapdir}/d2", 1)],
                            rank="all", status=status, path="/d0")

        gids = {r: self.fs.get_rank(rank=r, status=status)['gid']
                for r in range(max_mds)}
        rank1 = self.fs.get_rank(rank=1, status=status)

        # Keep the files open throughout: the writes and fsyncs after a snap
        # then need nothing from another rank. Anything that did (an open,
        # say) would be queued behind the snap update on rank 1, and rank 1
        # would learn about the snap before the cap flush.
        #
        # Each file is s*chunk bytes long when snap s<s> is taken. After the
        # writes, sleep past ms_inject_delay_max so the delayed messages to
        # rank 1 drain before the next round.
        self.fs.mds_asok(['config', 'set', 'ms_inject_delay_probability', '1'],
                         mds_id=rank1['name'])
        try:
            self.mount_a.run_shell(["python3", "-c", dedent(f"""
                import os, time
                root = "{self.mount_a.mountpoint}"
                fds = [os.open(os.path.join(root, "{snapdir}/d2/f%d" % i), os.O_RDWR)
                       for i in range({nfiles})]
                for s in range(1, {nsnaps} + 1):
                    size = s * {chunk}
                    for fd in fds:
                        os.pwrite(fd, b"A" * size, 0)
                        os.fsync(fd)
                    t0 = time.time()
                    os.mkdir(os.path.join(root, "{snapdir}/.snap/s%d" % s))
                    t1 = time.time()
                    for fd in fds:
                        os.pwrite(fd, b"B" * ({chunk} // 2), size)
                        os.fsync(fd)
                    print("s%d: mksnap %.1fs, flushes %.1fs" %
                          (s, t1 - t0, time.time() - t1), flush=True)
                    time.sleep(8)
                for fd in fds:
                    os.close(fd)
                """)], timeout=900)
        finally:
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_probability', '0'],
                             mds_id=rank1['name'])

        # no rank may have aborted on a newly corrupt dentry
        status = self.fs.status()
        for r, gid in gids.items():
            self.assertEqual(self.fs.get_rank(rank=r, status=status)['gid'], gid,
                             f"rank {r} was replaced")

        # check the snaps from a fresh client, not from cached snap inodes
        expected = {f"{snapdir}/.snap/s{s}/d2/f{i}": s * chunk
                    for s in range(1, nsnaps + 1) for i in range(nfiles)}
        self.mount_a.umount_wait()
        self.mount_a.mount_wait()
        out = self.mount_a.run_python(dedent(f"""
            import json, os
            root = "{self.mount_a.mountpoint}"
            sizes = {{}}
            for p in {sorted(expected)!r}:
                try:
                    sizes[p] = os.stat(os.path.join(root, p)).st_size
                except FileNotFoundError:
                    sizes[p] = -1
            print(json.dumps(sizes))
            """))
        sizes = json.loads(out)
        bad = {p: sz for p, sz in sizes.items() if sz != expected[p]}
        self.assertEqual(bad, {}, "snapshot files missing (-1) or with wrong size")

        for s in range(0, nsnaps + 1):
            self.mount_a.run_shell(["rmdir", f"{snapdir}/.snap/s{s}"])
        self.mount_a.run_shell(["rm", "-rf", "d0"])

    def test_multimds_mksnap_cap_flush_before_snap_update(self):
        """
        check that a cap flush following a new snap is COWed into the snap on
        a rank that has not yet handled the snap update for it

        The rank taking the snap notifies the client and sends the snap update
        to the other ranks at the same time. Delay messages between MDSs on
        rank 1 so that the client flushes caps (follows=<new snap>) to rank 1
        before rank 1 learns about the snap. Rank 0 takes the snaps here.
        """
        self._test_cap_flush_before_snap_update(snap_rank=0, nsnaps=5)

    def test_multimds_mksnap_cap_flush_before_snap_update_non_tableserver(self):
        """
        same as test_multimds_mksnap_cap_flush_before_snap_update, with the
        snaps taken by a rank other than the snap tableserver (rank 0)

        Rank 1 holds the cap flush and queries the snap table on rank 0. When
        rank 2 takes the snap, the query reply (from rank 0) can reach rank 1
        before the snap update (from rank 2) does, and already shows the snap
        as committed. Rank 1 must keep holding the flush until it has handled
        the snap update. Both messages are delayed by a random amount, so this
        happens in about half of the rounds; take more snaps to hit it.
        """
        self._test_cap_flush_before_snap_update(snap_rank=2, nsnaps=8)

    def test_multimds_look_into_new_snapshot(self):
        """
        That a client can look into a snapshot as soon as it exists, also at a
        directory whose rank has not been told about the snapshot yet
        """
        # see _test_cap_flush_before_snap_update()
        for mds_id in self.mds_cluster.mds_ids:
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_type', 'mds'],
                             mds_id=mds_id)
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_max', '3'],
                             mds_id=mds_id)

        self.fs.set_allow_new_snaps(True)
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(["mkdir", "-p", "d0/d1"])
        self.mount_a.write_file("d0/d1/file", "x")
        self.mount_a.run_shell(["sync"])
        self.mount_a.setfattr("d0/d1", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d0/d1", 1)], rank=1, status=status, path="/d0/d1")
        # the first snapshot makes a snaprealm of d0
        self.mount_a.run_shell(["mkdir", "d0/.snap/s0"])

        rank1 = self.fs.get_rank(rank=1, status=status)
        self.fs.mds_asok(['config', 'set', 'ms_inject_delay_probability', '1'],
                         mds_id=rank1['name'])
        try:
            out = self.mount_a.run_shell(["python3", "-c", dedent(f"""
                import os, time
                d0 = os.path.join("{self.mount_a.mountpoint}", "d0")
                ino = os.stat(d0).st_ino
                missing = []
                for i in range(1, 6):
                    os.mkdir(d0 + "/.snap/s%d" % i)
                    for path in (d0 + "/.snap/s%d/d1/file" % i,
                                 d0 + "/d1/.snap/_s%d_%d/file" % (i, ino)):
                        try:
                            os.stat(path)
                        except FileNotFoundError:
                            missing.append(path)
                    time.sleep(3)
                # and one that does not exist
                assert not os.path.exists(d0 + "/d1/.snap/_s6_%d" % ino)
                print(missing)
                """)], timeout=300).stdout.getvalue()
        finally:
            self.fs.mds_asok(['config', 'set', 'ms_inject_delay_probability', '0'],
                             mds_id=rank1['name'])
        self.assertEqual(out.strip(), "[]")

        for i in range(6):
            self.mount_a.run_shell(["rmdir", f"d0/.snap/s{i}"])
        self.mount_a.run_shell(["rm", "-rf", "d0"])

    def test_multimds_past_parents(self):
        """
        check if past parents are properly recorded during across authority rename
        """
        self.fs.set_allow_new_snaps(True);
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell_payload("mkdir -p {d0,d1}/empty")
        self.mount_a.setfattr("d0", "ceph.dir.pin", "0")
        self.mount_a.setfattr("d1", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d0", 0), ("/d1", 1)], rank=0, status=status)

        self.mount_a.run_shell(["mkdir", "d0/d3"])
        self.mount_a.run_shell(["mkdir", "d0/.snap/s1"])
        snap_name = self.mount_a.run_shell(["ls", "d0/d3/.snap"]).stdout.getvalue()

        self.mount_a.run_shell(["mv", "d0/d3", "d1/d3"])
        snap_name1 = self.mount_a.run_shell(["ls", "d1/d3/.snap"]).stdout.getvalue()
        self.assertEqual(snap_name1, snap_name);

        self.mount_a.run_shell(["rmdir", "d0/.snap/s1"])
        snap_name1 = self.mount_a.run_shell(["ls", "d1/d3/.snap"]).stdout.getvalue()
        self.assertEqual(snap_name1, "");

        self.mount_a.run_shell(["rm", "-rf", "d0", "d1"])

    def test_multimds_hardlink(self):
        """
        check if hardlink snapshot works in multimds setup
        """
        self.fs.set_allow_new_snaps(True);
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell_payload("mkdir -p {d0,d1}/empty")

        self.mount_a.setfattr("d0", "ceph.dir.pin", "0")
        self.mount_a.setfattr("d1", "ceph.dir.pin", "1")
        self._wait_subtrees([("/d0", 0), ("/d1", 1)], rank=0, status=status)

        self.mount_a.run_python(dedent("""
            import os
            open(os.path.join("{path}", "d0/file1"), 'w').write("asdf")
            open(os.path.join("{path}", "d0/file2"), 'w').write("asdf")
            """.format(path=self.mount_a.mountpoint)
        ))

        self.mount_a.run_shell(["ln", "d0/file1", "d1/file1"])
        self.mount_a.run_shell(["ln", "d0/file2", "d1/file2"])

        self.mount_a.run_shell(["mkdir", "d1/.snap/s1"])

        self.mount_a.run_python(dedent("""
            import os
            open(os.path.join("{path}", "d0/file1"), 'w').write("qwer")
            """.format(path=self.mount_a.mountpoint)
        ))

        self.mount_a.run_shell(["grep", "asdf", "d1/.snap/s1/file1"])

        self.mount_a.run_shell(["rm", "-f", "d0/file2"])
        self.mount_a.run_shell(["grep", "asdf", "d1/.snap/s1/file2"])

        self.mount_a.run_shell(["rm", "-f", "d1/file2"])
        self.mount_a.run_shell(["grep", "asdf", "d1/.snap/s1/file2"])

        self.mount_a.run_shell(["rmdir", "d1/.snap/s1"])
        self.mount_a.run_shell(["rm", "-rf", "d0", "d1"])

    class SnapLimitViolationException(Exception):
        failed_snapshot_number = -1

        def __init__(self, num):
            self.failed_snapshot_number = num

    def get_snap_name(self, dir_name, sno):
            sname = "{dir_name}/.snap/s_{sno}".format(dir_name=dir_name, sno=sno)
            return sname

    def create_snap_dir(self, sname):
        self.mount_a.run_shell(["mkdir", sname])

    def delete_dir_and_snaps(self, dir_name, snaps):
        for sno in range(1, snaps+1, 1):
            sname = self.get_snap_name(dir_name, sno)
            self.mount_a.run_shell(["rmdir", sname])
        self.mount_a.run_shell(["rmdir", dir_name])

    def create_dir_and_snaps(self, dir_name, snaps):
        self.mount_a.run_shell(["mkdir", dir_name])

        for sno in range(1, snaps+1, 1):
            sname = self.get_snap_name(dir_name, sno)
            try:
                self.create_snap_dir(sname)
            except CommandFailedError as e:
                # failing at the last mkdir beyond the limit is expected
                if sno == snaps:
                    log.info("failed while creating snap #{}: {}".format(sno, repr(e)))
                    raise TestSnapshots.SnapLimitViolationException(sno)

    def test_mds_max_snaps_per_dir_default_limit(self):
        """
        Test the newly introudced option named mds_max_snaps_per_dir
        Default snaps limit is 100
        Test if the default number of snapshot directories can be created
        """
        self.create_dir_and_snaps("accounts", int(self.mds_max_snaps_per_dir))
        self.delete_dir_and_snaps("accounts", int(self.mds_max_snaps_per_dir))

    def test_mds_max_snaps_per_dir_with_increased_limit(self):
        """
        Test the newly introudced option named mds_max_snaps_per_dir
        First create 101 directories and ensure that the 101st directory
        creation fails. Then increase the default by one and see if the
        additional directory creation succeeds
        """
        # first test the default limit
        new_limit = int(self.mds_max_snaps_per_dir)
        self.fs.rank_asok(['config', 'set', 'mds_max_snaps_per_dir', repr(new_limit)])
        try:
            self.create_dir_and_snaps("accounts", new_limit + 1)
        except TestSnapshots.SnapLimitViolationException as e:
            if e.failed_snapshot_number == (new_limit + 1):
                pass
        # then increase the limit by one and test
        new_limit = new_limit + 1
        self.fs.rank_asok(['config', 'set', 'mds_max_snaps_per_dir', repr(new_limit)])
        sname = self.get_snap_name("accounts", new_limit)
        self.create_snap_dir(sname)
        self.delete_dir_and_snaps("accounts", new_limit)

    def test_mds_max_snaps_per_dir_with_reduced_limit(self):
        """
        Test the newly introudced option named mds_max_snaps_per_dir
        First create 99 directories. Then reduce the limit to 98. Then try
        creating another directory and ensure that additional directory
        creation fails.
        """
        # first test the new limit
        new_limit = int(self.mds_max_snaps_per_dir) - 1
        self.create_dir_and_snaps("accounts", new_limit)
        sname = self.get_snap_name("accounts", new_limit + 1)
        # then reduce the limit by one and test
        new_limit = new_limit - 1
        self.fs.rank_asok(['config', 'set', 'mds_max_snaps_per_dir', repr(new_limit)])
        try:
            self.create_snap_dir(sname)
        except CommandFailedError:
            # after reducing limit we expect the new snapshot creation to fail
            pass
        self.delete_dir_and_snaps("accounts", new_limit + 1)


class TestMonSnapsAndFsPools(CephFSTestCase):
    MDSS_REQUIRED = 3

    def test_disallow_monitor_managed_snaps_for_fs_pools(self):
        """
        Test that creation of monitor managed snaps fails for pools attached
        to any file-system
        """
        with self.assertRaises(CommandFailedError):
            self.fs.rados(["mksnap", "snap1"], pool=self.fs.get_data_pool_name())

        with self.assertRaises(CommandFailedError):
            self.fs.rados(["mksnap", "snap2"], pool=self.fs.get_metadata_pool_name())

        with self.assertRaises(CommandFailedError):
            test_pool_name = self.fs.get_data_pool_name()
            base_cmd = f'osd pool mksnap {test_pool_name} snap3'
            self.run_ceph_cmd(base_cmd)

        with self.assertRaises(CommandFailedError):
            test_pool_name = self.fs.get_metadata_pool_name()
            base_cmd = f'osd pool mksnap {test_pool_name} snap4'
            self.run_ceph_cmd(base_cmd)

    def test_attaching_pools_with_snaps_to_fs_fails(self):
        """
        Test that attempt to attach pool with snapshots to an fs fails
        """
        test_pool_name = 'snap-test-pool'
        base_cmd = f'osd pool create {test_pool_name}'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        self.assertEqual(ret, 0)

        self.fs.rados(["mksnap", "snap3"], pool=test_pool_name)

        base_cmd = f'fs add_data_pool {self.fs.name} {test_pool_name}'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        self.assertEqual(ret, errno.EOPNOTSUPP)

        # cleanup
        self.fs.rados(["rmsnap", "snap3"], pool=test_pool_name)
        base_cmd = f'osd pool delete {test_pool_name}'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)

    def test_using_pool_with_snap_fails_fs_creation(self):
        """
        Test that using a pool with snaps for fs creation fails
        """
        base_cmd = 'osd pool create test_data_pool'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        self.assertEqual(ret, 0)
        base_cmd = 'osd pool create test_metadata_pool'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        self.assertEqual(ret, 0)

        self.fs.rados(["mksnap", "snap4"], pool='test_data_pool')

        base_cmd = 'fs new testfs test_metadata_pool test_data_pool'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        self.assertEqual(ret, errno.EOPNOTSUPP)

        # cleanup
        self.fs.rados(["rmsnap", "snap4"], pool='test_data_pool')
        base_cmd = 'osd pool delete test_data_pool'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)
        base_cmd = 'osd pool delete test_metadata_pool'
        ret = self.get_ceph_cmd_result(args=base_cmd, check_status=False)


class TestSnapFlush(CephFSTestCase):
    """
    What clients see of a file and of its snapshots, when a client still has to
    flush metadata for a snapshot, or has just done so.
    """
    CLIENTS_REQUIRED = 2
    MDSS_REQUIRED = 2

    def setUp(self):
        super().setUp()
        self._stopped = {}

    def tearDown(self):
        for mount in list(self._stopped):
            self._resume(mount)
        super().tearDown()

    def _stop(self, mount):
        """
        The client does nothing until _resume(), not even answer the MDS.
        """
        pid = None
        if isinstance(mount, FuseMount):
            pid = str(mount.get_client_pid())
            mount.client_remote.run(args=['sudo', 'kill', '-STOP', pid])
        else:
            mount.suspend_netns()
        self._stopped[mount] = pid

    def _resume(self, mount):
        pid = self._stopped.pop(mount)
        if pid:
            mount.client_remote.run(args=['sudo', 'kill', '-CONT', pid])
        else:
            mount.resume_netns()

    def _caps(self, mount, path, rank=0):
        ino = mount.path_to_ino(path)
        client_id = int(mount.get_global_id())
        inode = self.fs.rank_asok(['dump', 'inode', str(ino)], rank=rank)
        for cap in inode['client_caps']:
            if cap['client_id'] == client_id:
                return cap['issued']
        return ''

    def _filelock(self, mount, path):
        ino = mount.path_to_ino(path)
        inode = self.fs.rank_asok(['dump', 'inode', str(ino)])
        return inode['filelock'].get('state', 'sync')

    def _num_strays(self):
        return self.fs.rank_asok(['perf', 'dump',
                                  'mds_cache'])['mds_cache']['num_strays']

    def _open_rdwr(self, mount, path, snap=None, rank=0):
        """
        Hold a file open for writing, until the process is killed.  When snap is
        there, change the file and flush that.  This does not look up the file,
        for which the other client would have to give up its caps.
        """
        path = os.path.join(mount.hostfs_mntpt, path)
        snap = snap and os.path.join(os.path.dirname(path), '.snap', snap)
        p = mount._run_python(dedent(f"""
            import os, time
            fd = os.open("{path}", os.O_RDWR)
            while not os.path.exists("{snap}"):
                time.sleep(0.2)
            os.pwrite(fd, b"x", 2)
            os.fsync(fd)
            while True:
                time.sleep(1)
            """))
        mount.background_procs.append(p)
        self.wait_until_true(lambda: 'w' in self._caps(mount, path, rank),
                             timeout=30)
        return p

    def _wait_for_marker(self, mount, path):
        """
        Wait for a file that a process on the client machine writes, outside of
        the file system.  Returns what is in the file, and removes it.
        """
        content = StringIO()
        self.wait_until_true(
            lambda: mount.client_remote.run(args=['cat', path], stdout=content,
                                            check_status=False).returncode == 0,
            timeout=30)
        mount.client_remote.run(args=['rm', path])
        return content.getvalue().strip()

    def _open_to_read(self, mount, path):
        """
        Hold a file open, until the process is killed.
        """
        name = os.path.join(mount.hostfs_mntpt, path)
        marker = os.path.join(mount.test_dir, 'open_' + os.path.basename(path))
        p = mount._run_python(dedent(f"""
            import time
            f = open("{name}")
            f.read(1)
            open("{marker}", "w").close()
            while True:
                time.sleep(1)
            """))
        mount.background_procs.append(p)
        self._wait_for_marker(mount, marker)
        return p

    def _size(self, path, mount=None):
        """
        Without waiting for ever if the MDS does not answer.
        """
        p = (mount or self.mount_a).run_shell(['stat', '-c', '%s', path],
                                              wait=False)
        self.wait_until_true(lambda: p.finished, timeout=60)
        p.wait()
        return int(p.stdout.getvalue())

    def _split_snapped_inode(self):
        """
        Two clients hold d/f open for writing while two snapshots are taken,
        and the MDS makes one copy of the inode for both snapshots.  mount_a has
        nothing to flush for them, so the MDS learns that only when it closes
        the file.  mount_b has changed the file between the snapshots.  When it
        flushes that, the MDS splits the copy.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd'])
        a.write_file('d/f', 'x')
        b.run_shell(['ls', '-l', 'd'])
        held_a = self._open_rdwr(a, 'd/f', snap='s2')
        held_b = self._open_rdwr(b, 'd/f')
        a.run_shell(['mkdir', 'd/.snap/s1'])
        b.run_python(dedent(f"""
            import os
            fd = os.open("{os.path.join(b.hostfs_mntpt, 'd/f')}", os.O_RDWR)
            os.pwrite(fd, b"x", 1)
            """))
        self._stop(b)
        # mount_a changes the file after this
        a.run_shell(['mkdir', 'd/.snap/s2'])
        time.sleep(3)
        self._resume(b)
        time.sleep(3)
        # everything is flushed now
        a.kill_background(held_a)
        b.kill_background(held_b)

    def test_read_after_split(self):
        """
        That a snapped file can be read when all clients have flushed.
        """
        self._split_snapped_inode()
        for path, size in (('d/f', 3), ('d/.snap/s2/f', 2), ('d/.snap/s1/f', 1)):
            self.assertEqual(self._size(path), size, path)

    def test_read_after_split_and_unlink(self):
        """
        That the MDS survives a look at a snapped file when the live file is
        gone.
        """
        self._split_snapped_inode()
        gid = self.fs.get_rank()['gid']
        self.mount_a.run_shell(['rm', 'd/f'])
        self.wait_until_equal(self._num_strays, expect_val=0, timeout=60)
        self.assertEqual(self._size('d/.snap/s1/f'), 1)
        self.assertEqual(self.fs.get_rank()['gid'], gid)

    def test_read_while_writer_may_buffer(self):
        """
        That a look into a snapshot makes a writer flush, even if the MDS lets
        others read the live file while the writer may still buffer changes
        (state xsyn of the filelock).
        """
        a, b = self.mount_a, self.mount_b
        # Usually the MDS helps a waiting reader after a while.
        self.config_set('mds', 'mds_freeze_tree_timeout', 3600)
        a.run_shell(['mkdir', 'd'])
        for name in ('f', 'g'):
            b.write_file(f'd/{name}', 'x')
        b.run_shell(['sync'])
        # The MDS makes a copy only of the inode that changes later.
        held = [self._open_rdwr(b, 'd/f'), self._open_rdwr(b, 'd/g', snap='s1')]
        a.run_shell(['mkdir', 'd/.snap/s1'])
        time.sleep(3)
        for name in ('f', 'g'):
            self.fs.rank_asok(['lock', 'path', '/d/' + name, 'file:r'])
            self.wait_until_equal(lambda: self._filelock(b, 'd/' + name),
                                  expect_val='xsyn', timeout=30)
        for name in ('f', 'g'):
            p = a.run_shell(['cat', f'd/.snap/s1/{name}'], wait=False)
            self.wait_until_true(lambda: p.finished, timeout=30)
            p.wait()
            self.assertEqual(p.stdout.getvalue(), 'x')
        for p in held:
            b.kill_background(p)

    def test_read_when_writer_has_no_file_caps(self):
        """
        That a look into a snapshot makes a client flush that has write caps
        for the mode and the xattrs of the file only, and none for the data.
        """
        a, b = self.mount_a, self.mount_b
        self.config_set('mds', 'mds_freeze_tree_timeout', 3600)
        a.run_shell(['mkdir', 'd'])
        b.write_file('d/f', 'x')
        b.run_shell(['sync'])
        held = self._open_rdwr(b, 'd/f')
        a.run_shell(['mkdir', 'd/.snap/s1'])
        # From now on the filelock is held for reading.  A look into a snapshot
        # that is still served by the live inode moves it to SYNC.
        self.fs.rank_asok(['lock', 'path', '/d/f', 'file:r'])
        self.assertEqual(self._size('d/.snap/s1/f'), 1)
        time.sleep(1)
        caps = self._caps(b, 'd/f')
        self.assertIn('Asx', caps)
        self.assertNotIn('w', caps)
        self.assertNotIn('b', caps)
        a.run_shell(['mkdir', 'd/.snap/s2'])
        b.run_shell(['chmod', '600', 'd/f'])
        b.run_shell(['sync'])
        for name in ('s1', 's2'):
            self.assertEqual(self._size(f'd/.snap/{name}/f'), 1)
        b.kill_background(held)

    def test_read_second_of_two_snapshots(self):
        """
        That a file in a snapshot has all changes that were made before, also
        when the client has flushed for an older snapshot only, and the MDS has
        one inode for both.
        (Only the kernel client flushes for one after the other, each time when
        it has written back the data.)
        """
        a, b = self.mount_a, self.mount_b
        size = 64 << 20
        a.run_shell(['mkdir', 'd'])
        # The size of the file stays the same.  Otherwise the MDS would change
        # the inode, and make a copy, after each snapshot.
        a.run_python(dedent(f"""
            import os
            d = "{os.path.join(a.hostfs_mntpt, 'd')}"
            fd = os.open(d + "/f", os.O_CREAT | os.O_RDWR)

            def write(c, start, end):
                while start < end:
                    start += os.pwrite(fd, c * (end - start), start)

            write(b"a", 0, {size})
            os.fsync(fd)
            write(b"b", 0, 4096)
            os.mkdir(d + "/.snap/s1")
            write(b"c", 4096, {size})
            os.mkdir(d + "/.snap/s2")
            """))
        # this makes the copy of the inode
        b.run_shell(['chmod', '600', 'd/f'])
        flush = a.run_shell(['sync', 'd/f'], wait=False)
        # the end of the file is written back last
        for snap, rest in (('s2', 'c'), ('s1', 'a')):
            p = b.run_shell_payload(f"""
                tail -c 4096 d/.snap/{snap}/f | tr -d {rest} | wc -c
                head -c 4096 d/.snap/{snap}/f | tr -d b | wc -c
                wc -c < d/.snap/{snap}/f
                """)
            self.assertEqual(p.stdout.getvalue().split(),
                             ['0', '0', str(size)], snap)
        flush.wait()

    def _run_in_two_steps(self, mount, first, second):
        """
        Start a program that stops itself after the first step.  Returns the
        process and a function to send it a signal:  CONT for the second step.
        """
        marker = os.path.join(mount.test_dir, 'first_step')
        p = mount._run_python('\n'.join(('import os, signal, time', dedent(first), dedent(f"""
            with open("{marker}.tmp", "w") as f:
                f.write(str(os.getpid()))
            os.rename("{marker}.tmp", "{marker}")
            os.kill(os.getpid(), signal.SIGSTOP)
            """), dedent(second))))
        mount.background_procs.append(p)
        pid = self._wait_for_marker(mount, marker)
        return p, lambda sig: mount.client_remote.run(args=['kill', f'-{sig}', pid])

    def test_write_after_look_into_snapshot(self):
        """
        That clients can write to a file again when somebody has looked into a
        new snapshot of it.  Here the request for the snapshot has to wait just
        until the MDS is about to give the write caps back to the clients.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd'])
        a.write_file('d/f', 'x')
        ino = a.path_to_ino('d/f')

        def filelock(state):
            inode = self.fs.rank_asok(['dump', 'inode', str(ino)])
            return inode['filelock'].get('state', 'sync') == state

        # With two writers, none of them gets the file for itself.
        held = self._open_rdwr(b, 'd/f')
        writer, signal_writer = self._run_in_two_steps(a, f"""
            fd = os.open("{os.path.join(a.hostfs_mntpt, 'd/f')}", os.O_RDWR)
            os.pwrite(fd, b"x", 0)
            os.fsync(fd)
            """, """
            os.pwrite(fd, b"y", 0)
            """)
        other, signal_other = self._run_in_two_steps(a, """
            import cephfs as libcephfs
            fs = libcephfs.LibCephFS(conffile='')
            fs.mount()
            """, """
            fs.stat("/d/f")
            while True:
                time.sleep(1)
            """)
        a.run_shell(['mkdir', 'd/.snap/s1'])
        self.wait_until_true(lambda: filelock('mix'), timeout=30)

        # The third client asks for the size, and the MDS has to wait for b.
        self._stop(b)
        signal_other('CONT')
        self.wait_until_true(lambda: filelock('mix->sync'), timeout=30)
        # The MDS gives the answer, and a cap with it, and wants that back at once.
        signal_other('STOP')
        self._resume(b)
        self.wait_until_true(lambda: filelock('sync->mix'), timeout=30)
        look = a.run_shell(['ls', 'd/.snap/s1'], wait=False)
        self.wait_until_true(
            lambda: 'waiting for clients to flush' in str(self.fs.rank_asok(['ops'])),
            timeout=30)
        signal_other('CONT')
        self.wait_until_true(lambda: look.finished, timeout=30)

        signal_writer('CONT')
        try:
            self.wait_until_true(lambda: writer.finished, timeout=30)
        finally:
            # A write that hangs cannot be killed, but this makes the MDS look at
            # the locks again.
            b.run_shell(['chmod', '600', 'd/f'])
        writer.wait()
        self.assertEqual(b.read_file('d/f').strip(), 'y')
        self.assertEqual(b.read_file('d/.snap/s1/f').strip(), 'x')
        b.kill_background(held)
        a.kill_background(other)

    def test_flush_after_snapshot_is_removed(self):
        """
        That the MDS survives when a client that had to flush for a snapshot
        gives up its caps, but the snapshot has been removed meanwhile.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd', 'e'])
        b.write_file('d/f', 'x')
        held = self._open_rdwr(b, 'd/f')
        gid = self.fs.get_rank()['gid']
        a.run_shell(['mkdir', 'd/.snap/s1', 'e/.snap/s2'])
        # this makes a copy of the inode, up to the newest snapshot anywhere
        a.run_shell(['chmod', '600', 'd/f'])
        b.run_shell(['touch', '-m', '-d', '@1000', 'd/f'])
        self._stop(b)
        # After 10 to 15 seconds the MDS asks mount_b to give up its caps.  It
        # gets that before it hears that the snapshot is gone.
        time.sleep(20)
        a.run_shell(['rmdir', 'd/.snap/s1'])
        self._resume(b)
        p = a.run_shell(['stat', '-c', '%Y', 'd/f'], wait=False)
        self.wait_until_true(lambda: p.finished, timeout=60)
        p.wait()
        self.assertEqual(int(p.stdout.getvalue()), 1000)
        self.assertEqual(self.fs.get_rank()['gid'], gid)
        b.kill_background(held)

    def test_xattr_after_look_into_snapshot(self):
        """
        That a client gets the new xattrs of a file, although it has seen them
        in a snapshot already.
        """
        a, b = self.mount_a, self.mount_b
        b.run_shell(['mkdir', 'd'])
        b.write_file('d/f', 'x')
        b.setfattr('d/f', 'user.k', 'old')
        b.run_shell(['sync'])
        # A lookup of the file would ask for its xattrs, so do not repeat it.
        p = a._run_python(dedent(f"""
            import os, time
            d = "{os.path.join(a.hostfs_mntpt, 'd')}"
            f = "/proc/self/fd/%d" % os.open(d + "/f", os.O_PATH)
            seen = [os.getxattr(f, "user.k")]
            while not os.path.exists(d + "/.snap/s1"):
                time.sleep(0.2)
            seen.append(os.getxattr(d + "/.snap/s1/f", "user.k"))
            # this gets more caps, also the one to cache xattrs
            os.open(f, os.O_RDWR)
            time.sleep(1)
            seen.append(os.getxattr(f, "user.k"))
            print(b" ".join(seen).decode())
            """))
        time.sleep(2)
        b.setfattr('d/f', 'user.k', 'new')
        b.run_shell(['sync'])
        b.run_shell(['mkdir', 'd/.snap/s1'])
        p.wait()
        self.assertEqual(p.stdout.getvalue().split(), ['old', 'new', 'new'])

    def test_xattr_while_snapflush_is_journaled(self):
        """
        That a client does not get the old xattrs of a file, and a cap to
        cache them, while the MDS journals a change that came with a snap flush.
        (The userspace client changes xattrs with a request; only the kernel
        client flushes them.)
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd'])
        b.write_file('d/f', 'x')
        b.run_shell(['sync'])
        for mount in (a, b):
            mount.run_shell(['ls', '-l', 'd'])
        # with the file open for writing, b gets the cap to change xattrs
        p = self._open_rdwr(b, 'd/f')
        self.assertIsNone(a.getfattr('d/f', 'user.k'))
        time.sleep(1)
        b.setfattr('d/f', 'user.k', 'new')
        self._stop(b)
        a.run_shell(['mkdir', 'd/.snap/s1'])
        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'])
        try:
            self._resume(b)
            time.sleep(2)
            get = a.run_shell(['getfattr', '--only-values', '-n', 'user.k',
                               'd/f'], wait=False)
            time.sleep(2)
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'])
        get.wait()
        self.assertEqual(get.stdout.getvalue(), 'new')
        self.assertEqual(a.getfattr('d/f', 'user.k'), 'new')
        b.kill_background(p)

    def _evict_in_snap_op(self, mount, args, event, rank=0):
        """
        Evict the client while its request waits for the snapserver, or for the
        journal of the rank that has the directory.
        """
        def asok(*cmd):
            return self.fs.rank_asok(list(cmd), rank=rank)

        addr = mount.get_global_addr()
        # A new session with that rank needs its journal, too.
        mount.run_shell(['ls', os.path.dirname(args[-1])])
        asok('config', 'set', 'mds_log_pause', 'true')
        try:
            mount.run_shell(args, wait=False, check_status=False)
            self.wait_until_true(lambda: event in str(asok('ops')), timeout=30)
            self.run_ceph_cmd('osd', 'blocklist', 'add', addr)
            self.wait_until_true(lambda: 'killing request' in str(asok('ops')),
                                 timeout=30)
        finally:
            asok('config', 'set', 'mds_log_pause', 'false')
        mount.umount_wait(force=True)
        mount.mount_wait()

    def _dump_snaptable(self):
        return self.fs.rank_asok(['dump', 'snaps', '--server'])

    def test_flush_after_snap_op_is_killed(self):
        """
        That a snapshot which is not created or removed after all, because the
        client has been evicted, does not keep other clients waiting
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd', 'e'])
        b.write_file('d/f', 'x')
        b.run_shell(['sync'])
        b.run_shell(['mkdir', 'd/.snap/s0'])

        for i, op in enumerate(('mksnap', 'rmsnap')):
            args = ['mkdir' if op == 'mksnap' else 'rmdir', 'e/.snap/x']
            self._evict_in_snap_op(a, args, op)
            # somebody else can do it
            b.run_shell(['timeout', '60'] + args)

            # The next flush for a snapshot is for one with a newer id than that
            # of the killed operation, and the last one before is older.
            size = 1000 * (i + 1)
            b.run_shell(['timeout', '60', 'python3', '-c', dedent(f"""
                import os
                fd = os.open("d/f", os.O_RDWR)
                os.write(fd, bytes({size}))
                os.mkdir("d/.snap/s{i + 1}")
                """)])
            for path in ('d/f', f'd/.snap/s{i + 1}/f'):
                out = a.run_shell(['timeout', '60', 'stat', '-c', '%s', path])
                self.assertEqual(int(out.stdout.getvalue()), size)

        snaps = self._dump_snaptable()
        self.assertEqual(len(snaps['pending_update']), 0)
        self.assertEqual(len(snaps['pending_destroy']), 0)

    def test_multimds_snap_op_is_killed_in_journal(self):
        """
        That a snapshot is created, renamed or removed if the client is evicted
        when that is on its way to the journal already
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'p1/d'])
        a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)

        for args, func, names in (
                # the first snapshot of a directory needs the journal twice
                (['mkdir', 'p1/d/.snap/x'], 'open_snaprealm_for_mksnap', []),
                (['mkdir', 'p1/d/.snap/x'], 'handle_client_mksnap', ['x']),
                (['mv', 'p1/d/.snap/x', 'p1/d/.snap/y'],
                 'handle_client_renamesnap', ['y']),
                (['rmdir', 'p1/d/.snap/y'], 'handle_client_rmsnap', [])):
            self._evict_in_snap_op(a, args, f'submit entry: {func}', rank=1)
            out = b.run_shell(['timeout', '60', 'ls', 'p1/d/.snap'])
            self.assertEqual(out.stdout.getvalue().split(), names)
            self.wait_until_true(
                lambda: not self._dump_snaptable()['pending_update'] and
                not self._dump_snaptable()['pending_destroy'], timeout=60)
            self.assertEqual([s['name'] for s in self._dump_snaptable()['snaps']],
                             names)
            # the MDS did not restart
            now = self.fs.status()
            for rank in (0, 1):
                self.assertEqual(self.fs.get_rank(rank=rank, status=now)['gid'],
                                 self.fs.get_rank(rank=rank, status=status)['gid'])

    def test_multimds_flush_after_rank_is_added(self):
        """
        That an MDS that has just been added does not wait for the update about a
        snapshot that has been created before
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'd', 'e'])
        b.write_file('d/f', 'x')
        b.run_shell(['sync'])
        b.run_shell(['mkdir', 'd/.snap/s0'])

        # The snapserver does not write that this one is committed before the
        # next tick, so the new rank sees it as pending.
        self.config_set('mds', 'mds_tick_interval', 60)
        time.sleep(6)   # it counts from the next tick on
        a.run_shell(['mkdir', 'e/.snap/x'])
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()
        self.assertTrue(self._dump_snaptable()['pending_update'])
        self.config_set('mds', 'mds_tick_interval', 5)

        a.setfattr('d', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/d', 1)], status=status, rank=1, timeout=150)
        b.run_shell(['timeout', '60', 'python3', '-c', dedent("""
            import os
            fd = os.open("d/f", os.O_RDWR)
            os.write(fd, bytes(1000))
            os.mkdir("d/.snap/s1")
            """)])
        for path in ('d/f', 'd/.snap/s1/f'):
            out = a.run_shell(['timeout', '60', 'stat', '-c', '%s', path])
            self.assertEqual(int(out.stdout.getvalue()), 1000)

    def test_snapshot_of_links_when_first_one_is_removed(self):
        """
        That a snapshot keeps the data of a file with hard links when its first
        name is removed, and then the others until there is only one
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'a', 'b', 'c'])
        files = [f'f{i}' for i in range(4)]
        for f in files:
            a.write_file(f'a/{f}', 'old')
            a.run_shell(['ln', f'a/{f}', f'b/{f}'])
            a.run_shell(['ln', f'a/{f}', f'c/{f}'])
        a.run_shell(['sync'])
        a.run_shell(['mkdir', 'b/.snap/s', 'c/.snap/s'])

        def wait_for_merge():
            # One of the other links becomes the primary one.
            a.run_shell(['ls', '-l', 'b', 'c'])
            self.wait_until_equal(self._num_strays, expect_val=0, timeout=60)

        a.run_shell(['rm'] + [f'a/{f}' for f in files])
        wait_for_merge()
        paths = []
        for i, f in enumerate(files):
            stays, gone = ('b', 'c') if i % 2 else ('c', 'b')
            a.run_shell(['rm', f'{gone}/{f}'])
            paths.append((stays, f))
        wait_for_merge()

        # with a client that has not seen the files
        for d, f in paths:
            b.run_shell(['dd', 'if=/dev/zero', f'of={d}/{f}', 'bs=3',
                         'count=1', 'conv=notrunc,fsync'])
        for d, f in paths:
            self.assertEqual(b.read_file(f'{d}/.snap/s/{f}').strip(), 'old')

    def test_snapshot_of_files_in_new_directory(self):
        """
        That a snapshot keeps the data of a file that is moved to a directory
        that is newer than the snapshot, when this directory gets a snapshot,
        or leaves the directory with the snapshots
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd', 'e'])
        for f in ('f1', 'f2'):
            a.write_file(f'd/{f}', 'old')
        a.run_shell(['sync'])
        a.run_shell(['mkdir', 'd/.snap/s'])

        a.run_shell(['mkdir', 'd/new1', 'd/new2'])
        a.run_shell(['mv', 'd/f1', 'd/new1/f1'])
        a.run_shell(['mv', 'd/f2', 'd/new2/f2'])
        a.run_shell(['mkdir', 'd/new1/.snap/s1'])
        a.run_shell(['mv', 'd/new2', 'e/new2'])

        # with a client that has not seen the files
        for f in ('d/new1/f1', 'e/new2/f2'):
            b.run_shell(['dd', 'if=/dev/zero', f'of={f}', 'bs=3', 'count=1',
                         'conv=notrunc,fsync'])
        for f in ('d/.snap/s/f1', 'd/.snap/s/f2', 'd/new1/.snap/s1/f1'):
            self.assertEqual(b.read_file(f).strip(), 'old', f)
        # The new directories were not there yet.
        self.assertEqual(b.ls('d/.snap/s'), ['f1', 'f2'])
        self.assertEqual(b.ls('d/new1/.snap'), ['s1'])
        self.assertEqual(b.ls('e/new2/.snap'), [])

    def test_new_directory_in_directory_with_snapshots(self):
        """
        That the snapshots of the parent that are older than a directory do not
        keep it when it is removed, and do not count for its limit
        """
        a = self.mount_a
        a.run_shell(['mkdir', 'd'])
        a.run_shell(['mkdir'] + [f'd/.snap/s{i}' for i in range(3)])

        a.run_shell(['mkdir', 'd/new'])
        a.setfattr('d/new', 'ceph.quota.max_files', '100')
        a.run_shell(['rmdir', 'd/new'])
        # A client keeps it, too, and with a snaprealm it has to be written back.
        a.umount_wait()
        self.fs.rank_asok(['flush', 'journal'])
        self.wait_until_equal(self._num_strays, expect_val=0, timeout=60)
        a.mount_wait()

        self.config_set('mds', 'mds_max_snaps_per_dir', 3)
        a.run_shell(['mkdir', 'd/new'])
        a.run_shell(['mkdir'] + [f'd/new/.snap/t{i}' for i in range(3)])
        with self.assertRaises(CommandFailedError):
            a.run_shell(['mkdir', 'd/new/.snap/t3'])

    def test_snapshot_after_open_file_has_moved(self):
        """
        That a snapshot keeps the data of a file that a client has open, when
        another client has moved the file or its directory there.  It makes a
        difference if the directory has been a snaprealm before (with a quota
        or a snapshot of its own), and if it comes from a directory without
        snapshots.  The snapshots of the old directory need the data, too.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'p0/d', 'p0/e', 'p1/quota', 'p1/own', 'p2'])
        files = ('p0/d/f', 'p0/f', 'p0/g', 'p0/h', 'p1/quota/f', 'p1/own/f',
                 'p1/moved')
        for f in files:
            a.write_file(f, 'old')
        a.run_shell(['sync'])
        a.run_shell(['mkdir', 'p1/.snap/s0'])
        a.run_shell(['mv', 'p1/moved', 'p0/moved'])
        a.setfattr('p1/quota', 'ceph.quota.max_files', '100')
        b.run_shell(['mkdir', 'p2/.snap/s0'])
        a.run_shell(['mkdir', 'p1/own/.snap/s1'])
        writer = a._run_python(dedent(f"""
            import os, time
            os.chdir("{a.hostfs_mntpt}")
            fds = [os.open(f, os.O_RDWR) for f in {files[:6]}]
            fds.append(os.open("p0/moved", os.O_RDWR))
            # the MDS has not journaled the first one when it gets the second
            os.rename("p0/e", "p2/e")
            os.rename("p0/h", "p2/e/h")
            os.mkdir("opened")
            while not os.path.exists("write"):
                time.sleep(0.2)
            for fd in fds:
                os.pwrite(fd, b"new", 0)
                os.fsync(fd)
            """))
        a.background_procs.append(writer)
        self.wait_until_true(lambda: 'opened' in b.ls(), timeout=30)

        b.run_shell(['mv', 'p0/d', 'p2/d'])
        b.run_shell(['mv', 'p0/f', 'p2/f'])
        a.run_shell(['mv', 'p0/g', 'p2/g'])
        b.run_shell(['mv', 'p0/moved', 'p2/moved'])
        b.run_shell(['mv', 'p1/own', 'p2/own'])
        b.run_shell(['mv', 'p1/quota', 'p2/quota'])
        b.run_shell(['mkdir', 'p2/.snap/s'])
        b.run_shell(['mkdir', 'write'])
        self.wait_until_true(lambda: writer.finished, timeout=30)
        writer.wait()
        for f in ('d/f', 'e/h', 'f', 'g', 'moved', 'own/f', 'quota/f'):
            self.assertEqual(b.read_file(f'p2/{f}').strip(), 'new', f)
            self.assertEqual(b.read_file(f'p2/.snap/s/{f}').strip(), 'old', f)
        for f in ('p1/.snap/s0/moved', 'p1/.snap/s0/own/f',
                  'p1/.snap/s0/quota/f', 'p2/own/.snap/s1/f'):
            self.assertEqual(b.read_file(f).strip(), 'old', f)

    def test_snapshot_after_mds_failure(self):
        """
        That a snapshot keeps the old version of a file that is removed, renamed
        or replaced, if the MDS fails before it has written the directory
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd', 'e'])
        files = ['removed', 'renamed', 'replaced', 'moved']
        for f in files:
            a.write_file(f'd/{f}', f'old {f}')
            if f != 'moved':
                # The inode keeps its old versions if it has had hard links.
                a.run_shell(['ln', f'd/{f}', f'e/{f}'])
                a.run_shell(['rm', f'e/{f}'])
        a.write_file('d/other', 'x')
        a.run_shell(['sync'])
        # The MDS does not truncate the removed files while they are open.  If
        # they are opened after the snapshot has been taken, it makes the old
        # versions then.
        held = [self._open_rdwr(b, f'd/{f}') for f in ('removed', 'replaced')]
        a.run_shell(['mkdir', 'd/.snap/s'])

        a.run_shell(['rm', 'd/removed'])
        a.run_shell(['mv', 'd/renamed', 'd/renamed2'])
        a.run_shell(['mv', 'd/other', 'd/replaced'])
        a.run_shell(['mv', 'd/moved', 'd/moved2'])
        # The changes have to be in the journal, or the client does them again.
        # "flush journal" would write the directories, too.
        a.run_shell(['sync', 'd'])
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        for p in held:
            b.kill_background(p)
        self.wait_until_true(
            lambda: self.fs.rank_asok(['perf', 'dump', 'mds_cache'])
            ['mds_cache']['strays_enqueued'] >= 2, timeout=60)

        # The snapshot does not get these new versions.  The directory e has no
        # snapshots.
        a.run_shell(['mv', 'd/moved2', 'e/moved2'])
        for f in ('d/renamed2', 'e/moved2'):
            a.run_shell(['dd', 'if=/dev/zero', f'of={f}', 'bs=3', 'count=1',
                         'conv=fsync'])

        # with a client that does not remember the files
        b.umount_wait()
        b.mount_wait()
        self.assertEqual({f: b.read_file(f'd/.snap/s/{f}') for f in files},
                         {f: f'old {f}' for f in files})

    def test_reader_of_moved_file_survives_mds_failure(self):
        """
        That a client gets a right message from a new MDS if another client has
        moved a file that it reads to a directory with a snapshot of its own,
        below one with a newer snapshot.  And that the next snapshot is right.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'd/sub'])
        a.run_shell(['mkdir', 'd/sub/.snap/s'])
        a.run_shell(['mkdir', 'd/.snap/newer'])
        # The snapshots must not know the file, it gets a snaprealm otherwise.
        a.write_file('d/sub/other', 'x')
        a.write_file('d/f', 'one')
        held = [self._open_to_read(a, f) for f in ('d/sub/other', 'd/f')]
        b.run_shell(['mv', 'd/f', 'd/sub/f'])

        self.fs.rank_fail()
        self.fs.wait_for_daemons(timeout=MDS_RESTART_GRACE)

        a.write_file('d/sub/f', 'two')
        b.run_shell(['mkdir', 'd/sub/.snap/s2'])
        a.write_file('d/sub/f', 'three')
        self.assertEqual(b.read_file('d/sub/.snap/s2/f').strip(), 'two')
        self.assertEqual(b.read_file('d/sub/f').strip(), 'three')
        for p in held:
            a.kill_background(p)

    def _reconnecting(self, client):
        """
        None if the client has no session
        """
        sessions = self.fs.rank_asok(['session', 'ls'])
        return {s['id']: s['reconnecting'] for s in sessions}.get(client)

    def test_client_is_evicted_while_mds_recovers(self):
        """
        That an MDS gets active when a client is evicted that has come back to
        it already, and that has to be told something about its snapshots
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'd/sub'])
        a.run_shell(['mkdir', 'd/sub/.snap/s'])
        a.run_shell(['mkdir', 'd/.snap/newer'])
        a.write_file('d/sub/f', 'old')
        self.fs.rank_asok(['flush', 'journal'])
        held = self._open_rdwr(a, 'd/sub/f')
        id_a, id_b = a.get_global_id(), b.get_global_id()

        # The MDS waits for the other client meanwhile.
        self._stop(b)
        self.fs.fail()
        self.fs.set_joinable()
        self.fs.wait_for_state('up:reconnect', reject='up:active',
                               timeout=MDS_RESTART_GRACE)
        gid = self.fs.get_rank()['gid']
        self.wait_until_true(lambda: self._reconnecting(id_a) is False, timeout=20)
        self.run_ceph_cmd('osd', 'blocklist', 'add', a.get_global_addr())
        self.wait_until_true(lambda: self._reconnecting(id_a) is None, timeout=20)
        self.fs.rank_asok(['session', 'evict', str(id_b)])
        self.fs.wait_for_state('up:active', timeout=MDS_RESTART_GRACE)
        self.assertEqual(self.fs.get_rank()['gid'], gid)

        self._resume(b)
        a.kill_background(held)
        for mount in (a, b):
            mount.umount_wait(force=True)
            mount.mount_wait()
            self.assertEqual(mount.read_file('d/sub/f').strip(), 'old')

    def test_reader_is_evicted_while_mds_recovers(self):
        """
        That nothing is left of a client that has come back to a new MDS, and was
        evicted before this MDS was active.  Another client has the same file
        open for writing.  The MDS must not change the locks of the file for it
        before it has looked at all clients.  An auth pin that is left from that
        keeps the directory from being split or exported.
        """
        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', 'd'])
        a.write_file('d/f', 'old')
        reader = self._open_to_read(a, 'd/f')
        writer = self._open_rdwr(b, 'd/f')
        ino = b.path_to_ino('d/f')
        id_a, id_b = a.get_global_id(), b.get_global_id()

        # The MDS waits for this one, which never comes back.
        marker = os.path.join(a.test_dir, 'client_id')
        other = a._run_python(dedent(f"""
            import cephfs as libcephfs
            import os, signal

            fs = libcephfs.LibCephFS(conffile='')
            fs.mount()
            with open("{marker}.tmp", "w") as f:
                f.write(str(fs.get_instance_id()))
            os.rename("{marker}.tmp", "{marker}")
            os.kill(os.getpid(), signal.SIGSTOP)
            """))
        a.background_procs.append(other)
        id_other = self._wait_for_marker(a, marker)

        self.fs.fail()
        self.fs.set_joinable()
        self.fs.wait_for_state('up:reconnect', reject='up:active',
                               timeout=MDS_RESTART_GRACE)
        gid = self.fs.get_rank()['gid']
        for client in (id_a, id_b):
            self.wait_until_true(lambda: self._reconnecting(client) is False,
                                 timeout=20)
        self.run_ceph_cmd('osd', 'blocklist', 'add', a.get_global_addr())
        self.wait_until_true(lambda: self._reconnecting(id_a) is None, timeout=20)
        self.fs.rank_asok(['session', 'evict', id_other])
        self.fs.wait_for_state('up:active', timeout=MDS_RESTART_GRACE)
        self.assertEqual(self.fs.get_rank()['gid'], gid)

        b.kill_background(writer)
        self.wait_until_true(
            lambda: self.fs.rank_asok(['dump', 'inode', str(ino)])['auth_pins'] == 0,
            timeout=60)

        a.kill_background(reader)
        a.kill_background(other)
        a.umount_wait(force=True)
        a.mount_wait()
        self.assertEqual(a.read_file('d/f').strip(), 'old')

    def test_multimds_reader_does_not_wait_for_next_tick(self):
        """
        That a rank writes its journal at once if a reader on another rank waits
        for a change that is in there, and does not leave it to the next tick
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        a, b = self.mount_a, self.mount_b
        a.run_shell(['mkdir', '-p', 'p0/d', 'p1/d'])
        a.setfattr('p0', 'ceph.dir.pin', '0')
        a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        for i in range(4):
            a.write_file(f'p1/d/f{i}', 'x')
            a.run_shell(['ln', f'p1/d/f{i}', f'p0/d/g{i}'])

        self.config_set('mds', 'mds_tick_interval', 60)
        time.sleep(6)   # it counts from the next tick on

        waited = []
        for i in range(4):
            # a asks rank 0, and b changes the file at rank 1
            a.run_shell(['stat', f'p0/d/g{i}'])
            b.run_shell(['chmod', '600', f'p1/d/f{i}'])
            start = time.time()
            p = a.run_shell(['stat', '-c', '%a', f'p0/d/g{i}'])
            waited.append(time.time() - start)
            self.assertEqual(p.stdout.getvalue().strip(), '600')
        log.info(f"waited: {waited}")
        self.assertLess(max(waited), 5)

    def _hold_snapflush(self, path, i, rank=0):
        """
        mount_a has a file open and nothing to flush for a new snapshot, but the
        MDS does not know that and has to ask.  That pins the inode.
        """
        d = os.path.dirname(path)
        self.mount_a.write_file(path, 'x')
        self.mount_a.run_shell(['sync'])
        held = self._open_rdwr(self.mount_a, path, rank=rank)
        self.mount_b.run_shell(['mkdir', f'{d}/.snap/s{i}'])
        self.mount_b.run_shell(['ln', path, f'{d}/link{i}'])
        return held

    def test_split_of_directory_does_not_wait_for_snapflush(self):
        """
        That a directory can be split right after a snapshot.  Until it is
        frozen for that, nobody can create anything there.
        """
        self.mount_a.run_shell(['mkdir', 'd'])
        waited = []
        for i in range(3):
            held = self._hold_snapflush(f'd/f{i}', i)
            frag = self.fs.rank_asok(['dirfrag', 'ls', '/d'])[0]
            self.fs.rank_asok(['dirfrag', 'split', '/d', frag['str'], '1'])
            start = time.time()
            self.mount_b.run_shell(['touch'] + [f'd/new{i}.{j}'
                                                for j in range(8)])
            waited.append(time.time() - start)
            self.mount_a.kill_background(held)
        log.info(f"waited: {waited}")
        self.assertLess(max(waited), 5)

    def test_multimds_rename_does_not_wait_for_snapflush(self):
        """
        That a file can move to another rank right after a snapshot
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d', 'p1/d'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        waited = []
        for i in range(3):
            held = self._hold_snapflush(f'p1/d/f{i}', i, rank=1)
            start = time.time()
            self.mount_b.run_shell(['mv', f'p1/d/f{i}', f'p0/d/f{i}'])
            waited.append(time.time() - start)
            self.mount_a.kill_background(held)
        log.info(f"waited: {waited}")
        self.assertLess(max(waited), 5)

    def _open_snaprealm(self, path):
        """
        The first snapshot of a directory does not get an id before the rank of
        the directory has written its journal.  The next one does.
        """
        self.mount_a.run_shell(['mkdir', f'{path}/.snap/first'])
        self.mount_a.run_shell(['rmdir', f'{path}/.snap/first'])

    def test_multimds_unlink_while_snapshot_is_created(self):
        """
        That a file gets a snapshot that is just being created in the directory
        of its primary link when its last remote link is removed
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        self.mount_a.write_file('p1/d1/f', 'old')
        self.mount_a.run_shell(['ln', 'p1/d1/f', 'p0/d0/g'])
        self.mount_a.run_shell(['mkdir', 'p0/other'])
        self._open_snaprealm('p1/d1')
        self.mount_a.run_shell(['sync'])

        # rank 1 has got the id for its snapshot, but cannot commit it
        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'], rank=1,
                          status=status)
        try:
            snap = self.mount_a.run_shell(['mkdir', 'p1/d1/.snap/s1'],
                                          wait=False)
            self.wait_until_true(
                lambda: self._dump_snaptable()['pending_update'], timeout=30)
            time.sleep(1)
            # it gets a higher id, so it has to wait for the first one
            newer = self.mount_a.run_shell(['mkdir', 'p0/other/.snap/s2'],
                                           wait=False)
            unlink = self.mount_b.run_shell(['rm', 'p0/d0/g'], wait=False)
            time.sleep(3)
            self.assertFalse(newer.finished)
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'],
                              rank=1, status=status)
        snap.wait()
        newer.wait()
        unlink.wait()

        # with a client that has not seen the file
        self.mount_b.umount_wait()
        self.mount_b.mount_wait()
        self.mount_b.run_shell(['dd', 'if=/dev/zero', 'of=p1/d1/f', 'bs=3',
                                'count=1', 'conv=notrunc,fsync'])
        self.assertEqual(self.mount_b.read_file('p1/d1/.snap/s1/f').strip(),
                         'old')

    def test_multimds_truncate_while_snapshot_is_created(self):
        """
        That a snapshot has the old data of a file with hard links that is
        truncated at another rank before that rank knows the snapshot
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        self.mount_a.write_file('p0/d0/f', 'old')
        self.mount_a.run_shell(['ln', 'p0/d0/f', 'p1/d1/g'])
        self._open_snaprealm('p1/d1')
        self.mount_a.run_shell(['sync'])

        # rank 1 has got the id for its snapshot, but cannot commit it
        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'], rank=1,
                          status=status)
        try:
            snap = self.mount_a.run_shell(['mkdir', 'p1/d1/.snap/s'],
                                          wait=False)
            self.wait_until_true(
                lambda: self._dump_snaptable()['pending_update'], timeout=30)
            time.sleep(1)
            truncate = self.mount_b.run_shell(['truncate', '-s', '1',
                                               'p0/d0/f'], wait=False)
            time.sleep(3)
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'],
                              rank=1, status=status)
        snap.wait()
        truncate.wait()

        self.mount_a.umount_wait()
        self.mount_a.mount_wait()
        self.assertEqual(self.mount_a.read_file('p1/d1/.snap/s/g').strip(),
                         'old')
        self.assertEqual(self.mount_a.read_file('p1/d1/g').strip(), 'o')

    def test_multimds_snapshots_of_two_ranks_at_once(self):
        """
        That a file with hard links gets both snapshots if two ranks create one
        at the same time, and the one that has got its id first is slower
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        self.mount_a.write_file('p0/d0/f', 'old')
        self.mount_a.run_shell(['ln', 'p0/d0/f', 'p1/d1/g'])
        self._open_snaprealm('p1/d1')
        self.mount_a.run_shell(['sync'])

        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'], rank=1,
                          status=status)
        try:
            snaps = [self.mount_a.run_shell(['mkdir', 'p1/d1/.snap/s'],
                                            wait=False)]
            self.wait_until_true(
                lambda: self._dump_snaptable()['pending_update'], timeout=30)
            time.sleep(1)
            snaps.append(self.mount_b.run_shell(['mkdir', 'p0/d0/.snap/t'],
                                                wait=False))
            time.sleep(3)
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'],
                              rank=1, status=status)
        for p in snaps:
            p.wait()

        # with a client that has not seen the file
        self.mount_b.umount_wait()
        self.mount_b.mount_wait()
        self.mount_b.run_shell(['dd', 'if=/dev/zero', 'of=p0/d0/f', 'bs=3',
                                'count=1', 'conv=notrunc,fsync'])
        self.mount_b.umount_wait()
        self.mount_b.mount_wait()
        for f in ('p1/d1/.snap/s/g', 'p0/d0/.snap/t/f'):
            self.assertEqual(self.mount_b.read_file(f).strip(), 'old', f)

    def test_multimds_move_out_of_snapshot(self):
        """
        That a snapshot keeps the data of a file that is moved to a directory
        of another rank, where the snapshot does not apply
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)

        # Rank 0 does the rename.  Rank 1 gets back the caps of the writer for
        # that, and keeps the inode as it was for the snapshot.  (The kernel
        # client gives them back late enough to show the problem.)
        files = [f'f{i}' for i in range(4)]
        for f in files:
            self.mount_a.write_file(f'p1/d1/{f}', 'old')
            self.mount_a.run_shell(['sync'])
            self.mount_b.run_shell(['mkdir', f'p1/d1/.snap/{f}'])
            self.mount_b.run_shell(['mv', f'p1/d1/{f}', f'p0/d0/{f}'])
            self.mount_a.run_shell(['dd', 'if=/dev/zero', f'of=p0/d0/{f}',
                                    'bs=3', 'count=1', 'conv=notrunc,fsync'])
        got = [self.mount_b.read_file(f'p1/d1/.snap/{f}/{f}') for f in files]
        self.assertEqual(got, ['old'] * 4)

    def test_multimds_snapshot_after_witness_of_rename_fails(self):
        """
        That a new snapshot has everything in a directory that has been moved
        from a directory with snapshots to another one, when the rank that has
        a part of it has failed after that
        """
        a, b = self.mount_a, self.mount_b
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        # Rank 1 does the renames, rank 0 has a part of what is moved.  It goes
        # on having something in src1, but not in src2.
        parts = [f'src{i}/dir/part' for i in (1, 2)] + ['src1/other']
        for d in parts + ['dst1', 'dst2']:
            a.run_shell(['mkdir', '-p', f'p/{d}/sub'])
        a.setfattr('p', 'ceph.dir.pin', '1')
        for d in parts:
            a.setfattr(f'p/{d}', 'ceph.dir.pin', '0')
        self._wait_subtrees([('/p', 1)] + [(f'/p/{d}', 0) for d in parts],
                            status=status, rank=0, path='/p', timeout=60)
        for i in (1, 2):
            a.run_shell(['mkdir', f'p/src{i}/.snap/a', f'p/dst{i}/.snap/b'])
        # so that the journal of rank 0 starts with these
        self.fs.rank_asok(['flush', 'journal'], rank=0, status=status)
        for i in (1, 2):
            sub = f'p/src{i}/dir/part/sub'
            a.run_shell(['mkdir', f'{sub}/.snap/c'])
            a.write_file(f'{sub}/f', 'old')
            a.run_shell(['sync', sub])
            a.run_shell(['mv', f'p/src{i}/dir', f'p/dst{i}/dir'])

        self.fs.rank_fail(rank=0)
        status = self.fs.wait_for_daemons()
        for i in (1, 2):
            a.run_shell(['timeout', '60', 'mkdir', f'p/dst{i}/.snap/new'])
            b.run_shell(['timeout', '60', 'dd', 'if=/dev/zero', 'bs=3',
                         f'of=p/dst{i}/dir/part/sub/f', 'count=1',
                         'conv=notrunc,fsync'])
        for i in (1, 2):
            ino = a.path_to_ino(f'p/dst{i}')
            self.assertIn(f'_new_{ino}', b.ls(f'p/dst{i}/dir/part/sub/.snap'))
            f = f'p/dst{i}/.snap/new/dir/part/sub/f'
            self.assertEqual(b.read_file(f).strip(), 'old')

    def test_multimds_move_hard_link_while_snapshot_is_created(self):
        """
        That a snapshot has the old state of a file that moves to another rank
        when the snapshot is taken in the directory of another link
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p0/links', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        self.mount_a.write_file('p1/d1/f', 'old')
        self.mount_a.run_shell(['ln', 'p1/d1/f', 'p0/links/g'])
        self.mount_a.run_shell(['sync'])

        # rank 1 hands over the file, but rank 0 does not hear of that yet
        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'], rank=1,
                          status=status)
        try:
            move = self.mount_a.run_shell(['mv', 'p1/d1/f', 'p0/d0/f'],
                                          wait=False)
            time.sleep(3)
            self.mount_b.run_shell(['timeout', '60', 'mkdir',
                                    'p0/links/.snap/s'])
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'],
                              rank=1, status=status)
        move.wait()
        self.mount_a.run_shell(['truncate', '-s', '1', 'p0/d0/f'])

        self.mount_a.umount_wait()
        self.mount_a.mount_wait()
        self.assertEqual(self.mount_a.read_file('p0/links/.snap/s/g').strip(),
                         'old')
        self.assertEqual(self.mount_a.read_file('p0/links/g').strip(), 'o')

    def test_multimds_first_snapshot_of_directory(self):
        """
        That the first snapshot of a directory is right if a client hears of it
        from one rank, and from another one what is in there: a directory that
        has a snapshot of its own, and files that the client has changed
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p/d/e'])
        self.mount_a.setfattr('p/d', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p/d', 1)], status=status, rank=1)

        self.mount_a.run_python(dedent(f"""
            import os
            os.chdir("{os.path.join(self.mount_a.hostfs_mntpt, 'p')}")
            os.stat("d")    # so that rank 0 tells us about the snapshot
            fds = [os.open(f, os.O_CREAT | os.O_RDWR) for f in ("d/g", "d/e/f")]
            os.mkdir("d/e/.snap/s1")
            for fd in fds:
                os.pwrite(fd, b"one", 0)
                os.fsync(fd)
                os.pwrite(fd, b"two", 0)
            os.mkdir("d/.snap/s2")
            for fd in fds:
                os.pwrite(fd, b"new", 0)
                os.fsync(fd)
            """))
        for path, data in (('p/d/.snap/s2/g', 'two'), ('p/d/.snap/s2/e/f', 'two'),
                           ('p/d/g', 'new'), ('p/d/e/f', 'new')):
            self.assertEqual(self.mount_b.read_file(path), data, path)
        # the MDS did not restart
        now = self.fs.status()
        for rank in (0, 1):
            self.assertEqual(self.fs.get_rank(rank=rank, status=now)['gid'],
                             self.fs.get_rank(rank=rank, status=status)['gid'])

    def test_multimds_write_right_after_own_snapshot(self):
        """
        That a client knows its own snapshot when mkdir returns, also if it has
        caps only from another rank than that of the directory
        """
        # messages from one rank to the other are up to 0.05 seconds late
        for opt, val in (('type', 'mds'), ('probability', '1'), ('max', '0.05')):
            self.config_set('mds', f'ms_inject_delay_{opt}', val)
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p/d/e'])
        self.mount_a.setfattr('p/d', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p/d', 1)], status=status, rank=1)

        # Any rank can answer when a client mounts the directory.  Rank 1 does it
        # in every second case.
        mounted = False
        for i in range(20):
            self.mount_b.umount_wait()
            self.mount_b.mount_wait(cephfs_mntpt='/p/d')
            self.mount_b.run_shell(['touch', 'f'])
            ino = self.mount_a.path_to_ino('p/d')
            client = int(self.mount_b.get_global_id())
            caps = self.fs.rank_asok(['dump', 'inode', str(ino)], rank=0,
                                     status=status)['client_caps']
            if client not in [c['client_id'] for c in caps]:
                mounted = True
                break
        self.assertTrue(mounted)

        self.mount_b.run_python(dedent(f"""
            import os
            os.chdir("{self.mount_b.hostfs_mntpt}")
            fd = os.open("f", os.O_RDWR)
            for i in range(20):
                os.pwrite(fd, b"old%02d" % i, 0)
                os.mkdir(".snap/s%d" % i)
                os.pwrite(fd, b"new%02d" % i, 0)
                os.fsync(fd)
            """))
        got = [self.mount_a.read_file(f'p/d/.snap/s{i}/f') for i in range(20)]
        self.assertEqual(got, [f'old{i:02d}' for i in range(20)])

    def test_multimds_rm_hard_links_while_snapshot_is_created(self):
        """
        That a rank with a replica of a file does not crash when several links
        of the file are removed, and a snapshot is created at the same time
        """
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()

        self.mount_a.run_shell(['mkdir', '-p', 'p0/d0', 'p1/d1'])
        self.mount_a.setfattr('p0', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('p1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/p1', 1)], status=status, rank=1)
        self.mount_a.write_file('p1/d1/f1', 'x')
        self.mount_a.run_shell(['ln', 'p1/d1/f1', 'p1/d1/f2'])
        self.mount_a.run_shell(['ln', 'p1/d1/f1', 'p0/d0/g'])
        self.mount_a.run_shell(['sync'])
        # rank 0 gets a replica
        self.mount_b.run_shell(['stat', 'p0/d0/g'])

        # rank 1 answers the client, but cannot tell rank 0 before it has
        # written the journal
        self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'true'], rank=1,
                          status=status)
        try:
            self.mount_a.run_shell(['timeout', '60', 'rm', 'p1/d1/f1'])
            self.mount_b.run_shell(['timeout', '60', 'mkdir', 'p0/d0/.snap/s'])
            self.mount_a.run_shell(['timeout', '60', 'rm', 'p1/d1/f2'])
        finally:
            self.fs.rank_asok(['config', 'set', 'mds_log_pause', 'false'],
                              rank=1, status=status)
        time.sleep(3)

        # is it still there?
        self.fs.rank_asok(['status'], rank=0, status=status)
        self.assertEqual(self.mount_b.read_file('p0/d0/g').strip(), 'x')
        self.assertEqual(self.mount_b.read_file('p0/d0/.snap/s/g').strip(), 'x')

    def test_first_snapshot_after_hard_link_is_removed(self):
        """
        That a file stays as it was in the snapshots of a directory where it had
        a hard link, when its own directory gets its first snapshot and a client
        writes to the file that it has still open.  And that this snapshot is
        right, too, if the client knows already that the file has no link
        """
        self.mount_a.run_shell(['mkdir', 'links', 'a', 'b'])
        self.mount_a.run_python(dedent(f"""
            import os
            os.chdir("{self.mount_a.hostfs_mntpt}")
            for d in ("a", "b"):
                fd = os.open(d + "/f", os.O_CREAT | os.O_RDWR)
                os.link(d + "/f", "links/" + d)
                os.pwrite(fd, b"old", 0)
                os.fsync(fd)
                os.mkdir("links/.snap/" + d)
                os.unlink("links/" + d)
                if d == "b":
                    # when the link is gone in the journal of the MDS, too, its
                    # next reply has the new snaprealm of the file
                    os.fsync(os.open("links", os.O_RDONLY))
                    os.setxattr(fd, "user.k", b"v")
                    os.pwrite(fd, b"mid", 0)      # not written out yet
                os.mkdir(d + "/.snap/s")
                os.pwrite(fd, b"new", 0)
                os.fsync(fd)
            """))
        for path, data in (('links/.snap/a/a', 'old'), ('a/.snap/s/f', 'old'),
                           ('links/.snap/b/b', 'old'), ('b/.snap/s/f', 'mid'),
                           ('a/f', 'new'), ('b/f', 'new')):
            self.assertEqual(self.mount_b.read_file(path), data, path)

    def test_write_after_hard_link_is_removed(self):
        """
        That clients can write to a file which had a second hard link when a
        snapshot was taken.  The MDS must not name a snapshot twice, or the OSDs
        refuse the writes with EINVAL.  (Only the kernel client uses the list
        of snapshots as it gets it from the MDS.)
        """
        # directory with the snapshot, name to remove, name that stays
        cases = [('.', 'd/g', 'd/f'), ('d', 'd/g', 'd/f'),
                 ('.', 'd/f', 'd/g'), ('d', 'd/f', 'd/g')]
        a, b = self.mount_a, self.mount_b
        for i, (snapdir, gone, stays) in enumerate(cases):
            a.run_shell(['mkdir', '-p', f't{i}/d'])
            a.write_file(f't{i}/d/f', 'x')
            a.run_shell(['ln', f't{i}/d/f', f't{i}/d/g'])
            a.run_shell(['mkdir', f't{i}/{snapdir}/.snap/s1'])
            a.run_shell(['rm', f't{i}/{gone}'])
        a.run_shell(['sync'])

        for snap in ('s2', 's3'):
            for i, (snapdir, gone, stays) in enumerate(cases):
                # right after a snapshot, a write can fail with EAGAIN
                b.run_shell(['sleep', '1'])
                b.run_shell(['dd', 'if=/dev/zero', f'of=t{i}/{stays}', 'bs=100',
                             'count=1', 'oflag=sync'])
                a.run_shell(['mkdir', f't{i}/{snapdir}/.snap/{snap}'])

        for i, (snapdir, gone, stays) in enumerate(cases):
            for snap in ('s1', 's2', 's3'):
                a.run_shell(['rmdir', f't{i}/{snapdir}/.snap/{snap}'])


class TestDeletedNamesInSnapshot(CephFSTestCase):
    """
    Files and directories that a snapshot has, and that were deleted since.  If
    somebody looks for such a name in the live directory, the MDS remembers that
    it does not exist.  This must not hide the entry of the snapshot, which the
    MDS may have dropped from its cache.
    """
    MDSS_REQUIRED = 1
    CLIENTS_REQUIRED = 3

    DIRS = 100
    NAMES = ['file', 'stays', 'sub']

    def _python(self, mount, script):
        return mount.run_python(dedent(script).format(
            path=mount.hostfs_mntpt, dirs=self.DIRS))

    def _hide_names(self):
        """
        Get the MDS into the state where only its cache of missing names is left.
        """
        self.fs.set_allow_new_snaps(True)
        self._python(self.mount_a, """
            import os
            top = "{path}/top"
            for i in range({dirs}):
                d = top + "/d%d" % i
                os.makedirs(d + "/sub")
                for name in ("file", "stays", "sub/inner"):
                    open(d + "/" + name, "w").close()
            os.mkdir(top + "/.snap/s1")
            for i in range({dirs}):
                d = top + "/d%d" % i
                os.unlink(d + "/file")
                os.unlink(d + "/sub/inner")
                os.rmdir(d + "/sub")
            os.mkdir("{path}/hot")
            for i in range(12 * {dirs}):
                open("{path}/hot/h%d" % i, "w").close()
            os.sync()
            """)

        # start with an empty cache, and without bloom filters for the names
        for mount in (self.mount_a, self.mount_b, self.mount_c):
            mount.umount_wait()
        self.fs.flush()
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        for mount in (self.mount_a, self.mount_b, self.mount_c):
            mount.mount_wait()

        # files in use keep the upper part of the MDS cache busy
        for mount in (self.mount_b, self.mount_c):
            self._python(mount, """
                import os
                for i in range(12 * {dirs}):
                    os.stat("{path}/hot/h%d" % i)
                """)

        # the MDS loads the directories, and later somebody looks for the names
        self._python(self.mount_a, """
            import os
            for names in (("no_such_name",), ("file", "sub")):
                for i in range({dirs}):
                    for name in names:
                        assert not os.path.exists("{path}/top/d%d/%s" % (i, name))
            """)
        self.mount_a.umount_wait()

        # drop the oldest part of the cache: what came with the directories
        self.config_set('mds', 'mds_cache_trim_decay_rate', '100000')
        self.config_set('mds', 'mds_cache_trim_threshold', str(5 * self.DIRS))
        time.sleep(1)
        self.fs.ranks_tell(["cache", "drop", "1"])
        self.config_rm('mds', 'mds_cache_trim_threshold')
        self.config_rm('mds', 'mds_cache_trim_decay_rate')

    def _missing_names(self):
        return json.loads(self._python(self.mount_b, """
            import json, os
            missing = []
            for i in range({dirs}):
                d = "{path}/top/.snap/s1/d%d" % i
                missing += [d + "/" + name for name in ("file", "stays", "sub", "sub/inner")
                            if not os.path.exists(d + "/" + name)]
                missing += ["listing of %s: %s" % (d, name) for name in ("file", "stays", "sub")
                            if name not in os.listdir(d)]
            print(json.dumps(missing))
            """))

    def test_names_are_found(self):
        """
        That lookups and listings of the snapshot still have them.
        """
        self._hide_names()
        self.assertEqual(self._missing_names(), [])

    def test_names_survive_split(self):
        """
        That they are not lost for ever when the MDS splits the directories.  It
        writes the new parts from its cache then.
        """
        self._hide_names()
        self._missing_names()
        for i in range(self.DIRS):
            self.fs.rank_asok(['dirfrag', 'split', f'/top/d{i}', '0/0', '1'])
        time.sleep(5)
        self.fs.flush()
        self.fs.ranks_tell(["cache", "drop"])
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        self.assertEqual(self._missing_names(), [])


class TestSnapshotOfFilesOnTwoRanks(CephFSTestCase):
    """
    A directory can have hard links to files that belong to another rank.  Only
    that rank knows which attributes they have in a snapshot.
    """
    MDSS_REQUIRED = 2
    CLIENTS_REQUIRED = 2

    FILES = 24

    def _python(self, mount, script):
        return mount.run_python(dedent(script).format(
            path=mount.hostfs_mntpt, files=self.FILES))

    def test_attributes_after_listing(self):
        """
        That a client which has listed the snapshot does not see the attributes
        that the files have now.
        """
        self.fs.set_allow_new_snaps(True)
        self.fs.set_max_mds(2)
        status = self.fs.wait_for_daemons()
        self.mount_a.run_shell(['mkdir', '-p', 'top/r0/d', 'top/r1/d'])
        self.mount_a.setfattr('top', 'ceph.dir.pin', '0')
        self.mount_a.setfattr('top/r1', 'ceph.dir.pin', '1')
        self._wait_subtrees([('/top/r1', 1)], status=status, rank=1)

        # every file has a name in both directories, and changes after the snapshot
        self.mount_b.umount_wait()
        self._python(self.mount_a, """
            import os
            def name(i, link):
                return "{path}/top/r%d/d/%s%d" % ((i + link) % 2, "link" if link else "file", i)
            for i in range({files}):
                with open(name(i, 0), "w") as f:
                    f.write("x" * 100)
                os.utime(name(i, 0), (1000, 1000))
                os.link(name(i, 0), name(i, 1))
            os.sync()
            os.mkdir("{path}/top/.snap/s")
            for i in range({files}):
                n = name(i, i // 2 % 2)
                if i % 3 == 0:
                    with open(n, "a") as f:
                        f.write("y" * 1000)
                elif i % 3 == 1:
                    os.truncate(n, 10)
                else:
                    os.utime(n, (2000, 2000))
            os.sync()
            """)

        self.mount_b.mount_wait()
        wrong = json.loads(self._python(self.mount_b, """
            import json, os
            wrong = []
            for r in ("r0/d", "r1/d"):
                d = "{path}/top/.snap/s/" + r
                for n in os.listdir(d):
                    s = os.stat(d + "/" + n)
                    with open(d + "/" + n) as f:
                        data = f.read()
                    if (s.st_size, s.st_mtime, data) != (100, 1000, "x" * 100):
                        wrong.append([r, n, s.st_size, s.st_mtime, len(data)])
            print(json.dumps(wrong))
            """))
        self.assertEqual(wrong, [])


class TestSnapshotReads(CephFSTestCase):
    """
    Requests and writes that reading should not cause.
    """
    MDSS_REQUIRED = 1
    CLIENTS_REQUIRED = 2

    FILES = 200

    def _open_requests(self):
        perf = self.fs.rank_asok(['perf', 'dump', 'mds_server'])
        return perf['mds_server']['req_open_latency']['avgcount']

    def _python(self, mount, script):
        return mount.run_python(dedent(script).format(
            path=mount.hostfs_mntpt, files=self.FILES))

    def test_open_without_request(self):
        """
        That a client does not ask the MDS each time when it opens a file in a snapshot.
        """
        self.fs.set_allow_new_snaps(True)
        self._python(self.mount_a, """
            import os
            os.makedirs("{path}/top/dir")
            for i in range({files}):
                with open("{path}/top/dir/file%d" % i, "w") as f:
                    f.write("data %d" % i)
            os.sync()
            os.mkdir("{path}/top/.snap/s")
            """)
        # nobody has a file open for writing
        self.mount_a.umount_wait()

        before = self._open_requests()
        wrong = json.loads(self._python(self.mount_b, """
            import json, os
            wrong = []
            d = "{path}/top/.snap/s/dir"
            for i in range({files}):
                with open("%s/file%d" % (d, i)) as f:
                    if f.read() != "data %d" % i:
                        wrong.append(i)
            print(json.dumps(wrong))
            """))
        self.assertEqual(wrong, [])
        self.assertLess(self._open_requests() - before, self.FILES // 10)

    def test_list_after_snapshot_is_removed(self):
        """
        That the MDS does not write each directory that it reads after a snapshot has been
        removed, only those with names that nobody needs any more.
        """
        self.fs.set_allow_new_snaps(True)
        self._python(self.mount_a, """
            import os
            for i in range({files}):
                os.makedirs("{path}/top/dir%d" % i)
                open("{path}/top/dir%d/file" % i, "w").close()
            open("{path}/top/dir0/other", "w").close()
            """)
        ino = self.mount_a.path_to_ino("top/dir0")
        # The files must not change any more, so that the snapshot needs nothing but the
        # name that is deleted.
        self.mount_a.umount_wait()
        self.fs.rank_tell(['flush', 'journal'])

        self.mount_b.run_shell(["mkdir", "top/.snap/s"])
        self.mount_b.run_shell(["rm", "top/dir0/file"])
        self.fs.rank_tell(['flush', 'journal'])
        self.mount_b.run_shell(["rmdir", "top/.snap/s"])
        self.fs.rank_tell(['flush', 'journal'])
        self.assertEqual(len(self.fs.list_dirfrag(ino)), 2)

        # The next MDS has nothing in its cache, and its counters start from zero.
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        names = self.mount_b.run_shell(["find", "top"]).stdout.getvalue().split()
        self.assertEqual(len(names), 2 * self.FILES + 1)

        self.fs.rank_tell(['flush', 'journal'])
        writes = self.fs.rank_asok(['perf', 'dump', 'mds'])['mds']['dir_commit']
        self.assertLess(writes, self.FILES // 10)
        self.assertEqual(self.fs.list_dirfrag(ino), ["other_head"])
