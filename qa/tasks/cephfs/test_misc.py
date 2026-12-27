from io import StringIO

from tasks.cephfs.fuse_mount import FuseMount
from tasks.cephfs.cephfs_test_case import CephFSTestCase, classhook
from teuthology.contextutil import safe_while
from teuthology.exceptions import CommandFailedError
from textwrap import dedent
from threading import Thread
import errno
import itertools
import platform
import time
import json
import logging
import os
import re

log = logging.getLogger(__name__)

class TestMisc(CephFSTestCase):
    CLIENTS_REQUIRED = 2

    def test_create_with_async_dirops_disabled(self):
        """Disabling async dirops must preserve the negotiated create reply."""
        for mount in (self.mount_a, self.mount_b):
            session = self.get_session(mount.get_global_id())
            features = session['client_metadata']['client_features']['feature_bits']
            if not int(features, 16) & (1 << 13):  # CEPHFS_FEATURE_DELEG_INO
                self.skipTest("Require clients supporting delegated inodes")

        option = 'mds_allow_async_dirops'
        original = self.fs.mds_asok(['config', 'get', option])[option]
        try:
            self.fs.mds_asok(['config', 'set', option, 'true'])
            self.mount_a.run_shell(['touch', 'async_enabled'], timeout=30)

            self.fs.mds_asok(['config', 'set', option, 'false'])
            # Exercise both a fresh session and a session opened before the
            # change. Neither may receive the legacy create-reply encoding.
            self.mount_b.umount_wait()
            self.mount_b.mount_wait()
            self.mount_b.run_shell(['touch', 'async_disabled_fresh'], timeout=30)
            self.mount_a.run_shell(['touch', 'async_disabled_existing'], timeout=30)

            self.fs.mds_asok(['config', 'set', option, 'true'])
            self.mount_a.run_shell(['touch', 'async_reenabled'], timeout=30)
        finally:
            self.fs.mds_asok(['config', 'set', option, str(original).lower()])

    def test_statfs_on_deleted_fs(self):
        """
        That statfs does not cause monitors to SIGSEGV after fs deletion.
        """

        self.mount_b.umount_wait()
        self.mount_a.run_shell_payload("stat -f .")
        self.fs.delete_all_filesystems()
        # This will hang either way, run in background.
        p = self.mount_a.run_shell_payload("stat -f .", wait=False, timeout=60, check_status=False)
        time.sleep(30)
        self.assertFalse(p.finished)
        # the process is stuck in uninterruptible sleep, just kill the mount
        self.mount_a.umount_wait(force=True)
        p.wait()

    def test_fuse_mount_on_already_mounted_path(self):
        if platform.system() != "Linux":
            self.skipTest("Require Linux platform")

        if not isinstance(self.mount_a, FuseMount):
            self.skipTest("Require FUSE client")

        # Try to mount already mounted path
        # expecting EBUSY error
        try:
            mount_cmd = ['sudo'] + self.mount_a._mount_bin + [self.mount_a.hostfs_mntpt]
            self.mount_a.client_remote.run(args=mount_cmd, stderr=StringIO(),
                    stdout=StringIO(), timeout=60, omit_sudo=False)
        except CommandFailedError as e:
            self.assertEqual(e.exitstatus, errno.EBUSY)
        else:
            self.fail("Expected EBUSY")

    def test_getattr_caps(self):
        """
        Check if MDS recognizes the 'mask' parameter of open request.
        The parameter allows client to request caps when opening file
        """

        if not isinstance(self.mount_a, FuseMount):
            self.skipTest("Require FUSE client")

        # Enable debug. Client will requests CEPH_CAP_XATTR_SHARED
        # on lookup/open
        self.mount_b.umount_wait()
        self.set_conf('client', 'client debug getattr caps', 'true')
        self.mount_b.mount_wait()

        # create a file and hold it open. MDS will issue CEPH_CAP_EXCL_*
        # to mount_a
        p = self.mount_a.open_background("testfile")
        self.mount_b.wait_for_visible("testfile")

        # this triggers a lookup request and an open request. The debug
        # code will check if lookup/open reply contains xattrs
        self.mount_b.run_shell(["cat", "testfile"])

        self.mount_a.kill_background(p)

    def test_root_rctime(self):
        """
        Check that the root inode has a non-default rctime on startup.
        """

        t = time.time()
        rctime = self.mount_a.getfattr(".", "ceph.dir.rctime")
        log.info("rctime = {}".format(rctime))
        self.assertGreaterEqual(float(rctime), t - 10)

    def test_fs_new(self):
        self.mount_a.umount_wait()
        self.mount_b.umount_wait()

        data_pool_name = self.fs.get_data_pool_name()

        self.fs.fail()

        self.run_ceph_cmd('fs', 'rm', self.fs.name, '--yes-i-really-mean-it')

        self.run_ceph_cmd('osd', 'pool', 'delete',
                          self.fs.metadata_pool_name,
                          self.fs.metadata_pool_name,
                           '--yes-i-really-really-mean-it')
        self.run_ceph_cmd('osd', 'pool', 'create',
                          self.fs.metadata_pool_name,
                          '--pg_num_min', str(self.fs.pg_num_min))

        # insert a garbage object
        self.fs.radosm(["put", "foo", "-"], stdin=StringIO("bar"))

        def get_pool_df(fs, name):
            try:
                return fs.get_pool_df(name)['objects'] > 0
            except RuntimeError:
                return False

        self.wait_until_true(lambda: get_pool_df(self.fs, self.fs.metadata_pool_name), timeout=30)

        try:
            self.run_ceph_cmd('fs', 'new', self.fs.name,
                              self.fs.metadata_pool_name,
                              data_pool_name)
        except CommandFailedError as e:
            self.assertEqual(e.exitstatus, errno.EINVAL)
        else:
            raise AssertionError("Expected EINVAL")

        self.run_ceph_cmd('fs', 'new', self.fs.name,
                          self.fs.metadata_pool_name,
                          data_pool_name, "--force")

        self.run_ceph_cmd('fs', 'fail', self.fs.name)

        self.run_ceph_cmd('fs', 'rm', self.fs.name,
                          '--yes-i-really-mean-it')

        self.run_ceph_cmd('osd', 'pool', 'delete',
                          self.fs.metadata_pool_name,
                          self.fs.metadata_pool_name,
                          '--yes-i-really-really-mean-it')
        self.run_ceph_cmd('osd', 'pool', 'create',
                          self.fs.metadata_pool_name,
                          '--pg_num_min', str(self.fs.pg_num_min))
        self.run_ceph_cmd('fs', 'new', self.fs.name,
                          self.fs.metadata_pool_name,
                          data_pool_name,
                          '--allow_dangerous_metadata_overlay')

    def test_cap_revoke_nonresponder(self):
        """
        Check that a client is evicted if it has not responded to cap revoke
        request for configured number of seconds.
        """
        session_timeout = self.fs.get_var("session_timeout")
        eviction_timeout = session_timeout / 2.0

        self.fs.mds_asok(['config', 'set', 'mds_cap_revoke_eviction_timeout',
                          str(eviction_timeout)])

        cap_holder = self.mount_a.open_background()

        # Wait for the file to be visible from another client, indicating
        # that mount_a has completed its network ops
        self.mount_b.wait_for_visible()

        # Simulate client death
        self.mount_a.suspend_netns()

        try:
            # The waiter should get stuck waiting for the capability
            # held on the MDS by the now-dead client A
            cap_waiter = self.mount_b.write_background()

            a = time.time()
            time.sleep(eviction_timeout)
            cap_waiter.wait()
            b = time.time()
            cap_waited = b - a
            log.info("cap_waiter waited {0}s".format(cap_waited))

            # check if the cap is transferred before session timeout kicked in.
            # this is a good enough check to ensure that the client got evicted
            # by the cap auto evicter rather than transitioning to stale state
            # and then getting evicted.
            self.assertLess(cap_waited, session_timeout,
                            "Capability handover took {0}, expected less than {1}".format(
                                cap_waited, session_timeout
                            ))

            self.assertTrue(self.mds_cluster.is_addr_blocklisted(
                self.mount_a.get_global_addr()))
            self.mount_a._kill_background(cap_holder)
        finally:
            self.mount_a.resume_netns()

    def test_filtered_df(self):
        pool_name = self.fs.get_data_pool_name()
        raw_df = self.fs.get_pool_df(pool_name)
        raw_avail = float(raw_df["max_avail"])
        out = self.get_ceph_cmd_stdout('osd', 'pool', 'get', pool_name,
                                       'size', '-f', 'json-pretty')
        _ = json.loads(out)

        proc = self.mount_a.run_shell(['df', '.'])
        output = proc.stdout.getvalue()
        fs_avail = output.split('\n')[1].split()[3]
        fs_avail = float(fs_avail) * 1024

        ratio = raw_avail / fs_avail
        self.assertTrue(0.9 < ratio < 1.1)

    def test_dump_inode(self):
        info = self.fs.mds_asok(['dump', 'inode', '1'])
        self.assertEqual(info['path'], "/")

    def test_dump_inode_hexademical(self):
        self.mount_a.run_shell(["mkdir", "-p", "foo"])
        ino = self.mount_a.path_to_ino("foo")
        self.assertTrue(type(ino) is int)
        info = self.fs.mds_asok(['dump', 'inode', hex(ino)])
        self.assertEqual(info['path'], "/foo")

    def test_dump_inode_empty_xattr(self):
        """
        Dumping an inode that has an xattr with an empty value must not
        crash the MDS. The value only lacks a buffer once it has been
        decoded, so restart the MDS to replay the inode from the journal
        before dumping it.
        """
        self.mount_a.run_shell(["mkdir", "-p", "foo"])
        self.mount_a.run_shell(["touch", "foo/bar"])
        self.mount_a.setfattr("foo/bar", "user.empty", "")
        ino = self.mount_a.path_to_ino("foo/bar")

        self.mount_a.umount_wait()
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        self.mount_a.mount_wait()
        self.mount_a.run_shell(["stat", "foo/bar"])

        info = self.fs.mds_asok(['dump', 'inode', str(ino)])
        self.assertEqual(info['path'], "/foo/bar")
        xattrs = {x['key']: x['val'] for x in info['xattrs']}
        self.assertEqual(xattrs.get('user.empty'), "")
        self.fs.mds_asok(['dump', 'tree', '/foo'])
        self.fs.mds_asok(['dump', 'cache'])

    def test_dump_dir(self):
        self.mount_a.run_shell(["mkdir", "-p", "foo/bar"])
        dirs = self.fs.mds_asok(['dump', 'dir', '/foo'])
        self.assertTrue(type(dirs) is list)
        for dir in dirs:
            self.assertEqual(dir['path'], "/foo")
            self.assertFalse("dentries" in dir)
        dirs = self.fs.mds_asok(['dump', 'dir', '/foo', '--dentry_dump'])
        self.assertTrue(type(dirs) is list)
        found_dentry = False
        for dir in dirs:
            self.assertEqual(dir['path'], "/foo")
            self.assertTrue(type(dir['dentries']) is list)
            if found_dentry:
                continue
            for dentry in dir['dentries']:
                if dentry['path'] == "foo/bar":
                    found_dentry = True
                    break
        self.assertTrue(found_dentry)

    def test_fs_lsflags(self):
        """
        Check that the lsflags displays the default state and the new state of flags
        """
        # Set some flags
        self.fs.set_joinable(False)
        self.fs.set_allow_new_snaps(False)
        self.fs.set_allow_standby_replay(True)

        lsflags = json.loads(self.get_ceph_cmd_stdout(
            'fs', 'lsflags', self.fs.name, "--format=json-pretty"))
        self.assertEqual(lsflags["joinable"], False)
        self.assertEqual(lsflags["allow_snaps"], False)
        self.assertEqual(lsflags["allow_multimds_snaps"], True)
        self.assertEqual(lsflags["allow_standby_replay"], True)

    def _test_sync_stuck_for_around_5s(self, dir_path, file_sync=False):
        self.mount_a.run_shell(["mkdir", dir_path])

        sync_dir_pyscript = dedent("""
                import os

                path = "{path}"
                dfd = os.open(path, os.O_DIRECTORY)
                os.fsync(dfd)
                os.close(dfd)
            """.format(path=dir_path))

        # run create/delete directories and test the sync time duration
        for i in range(300):
            for j in range(5):
                self.mount_a.run_shell(["mkdir", os.path.join(dir_path, f"{i}_{j}")])
            start = time.time()
            if file_sync:
                self.mount_a.run_shell(['python3', '-c', sync_dir_pyscript], timeout=4)
            else:
                self.mount_a.run_shell(["sync"], timeout=4)
            # the real duration should be less than the rough one
            duration = time.time() - start
            log.info(f"sync mkdir i = {i}, rough duration = {duration}")

            for j in range(5):
                self.mount_a.run_shell(["rm", "-rf", os.path.join(dir_path, f"{i}_{j}")])
            start = time.time()
            if file_sync:
                self.mount_a.run_shell(['python3', '-c', sync_dir_pyscript], timeout=4)
            else:
                self.mount_a.run_shell(["sync"], timeout=4)
            # the real duration should be less than the rough one
            duration = time.time() - start
            log.info(f"sync rmdir i = {i}, rough duration = {duration}")

        self.mount_a.run_shell(["rm", "-rf", dir_path])

    def test_filesystem_sync_stuck_for_around_5s(self):
        """
        To check whether the filesystem sync will be stuck to wait for the
        mdlog to be flushed for at most 5 seconds.
        """

        dir_path = "filesystem_sync_do_not_wait_mdlog_testdir"
        self._test_sync_stuck_for_around_5s(dir_path)

    def test_file_sync_stuck_for_around_5s(self):
        """
        To check whether the fsync will be stuck to wait for the mdlog to
        be flushed for at most 5 seconds.
        """

        dir_path = "file_sync_do_not_wait_mdlog_testdir"
        self._test_sync_stuck_for_around_5s(dir_path, True)

    def test_file_filesystem_sync_crash(self):
        """
        To check whether the kernel crashes when doing the file/filesystem sync.
        """

        stop_thread = False
        dir_path = "file_filesystem_sync_crash_testdir"
        self.mount_a.run_shell(["mkdir", dir_path])

        def mkdir_rmdir_thread(mount, path):
            #global stop_thread

            log.info(" mkdir_rmdir_thread starting...")
            num = 0
            while not stop_thread:
                n = num
                m = num
                for __ in range(10):
                    mount.run_shell(["mkdir", os.path.join(path, f"{n}")])
                    n += 1
                for __ in range(10):
                    mount.run_shell(["rm", "-rf", os.path.join(path, f"{m}")])
                    m += 1
                num += 10
            log.info(" mkdir_rmdir_thread stopped")

        def filesystem_sync_thread(mount, path):
            #global stop_thread

            log.info(" filesystem_sync_thread starting...")
            while not stop_thread:
                mount.run_shell(["sync"])
            log.info(" filesystem_sync_thread stopped")

        def file_sync_thread(mount, path):
            #global stop_thread

            log.info(" file_sync_thread starting...")
            pyscript = dedent("""
                    import os

                    path = "{path}"
                    dfd = os.open(path, os.O_DIRECTORY)
                    os.fsync(dfd)
                    os.close(dfd)
                """.format(path=path))

            while not stop_thread:
                mount.run_shell(['python3', '-c', pyscript])
            log.info(" file_sync_thread stopped")

        td1 = Thread(target=mkdir_rmdir_thread, args=(self.mount_a, dir_path,))
        td2 = Thread(target=filesystem_sync_thread, args=(self.mount_a, dir_path,))
        td3 = Thread(target=file_sync_thread, args=(self.mount_a, dir_path,))

        td1.start()
        td2.start()
        td3.start()
        time.sleep(1200) # run 20 minutes
        stop_thread = True
        td1.join()
        td2.join()
        td3.join()
        self.mount_a.run_shell(["rm", "-rf", dir_path])

    def test_dump_inmemory_log_on_client_eviction(self):
        """
        That the in-memory logs are dumped during a client eviction event.
        """
        self.fs.mds_asok(['config', 'set', 'debug_mds', '1/10'])
        self.fs.mds_asok(['config', 'set', 'mds_extraordinary_events_dump_interval', '1'])
        mount_a_client_id = self.mount_a.get_global_id()
        infos = self.fs.status().get_ranks(self.fs.id)

        #evict the client
        self.fs.mds_asok(['session', 'evict', "%s" % mount_a_client_id])
        time.sleep(10) #wait for 10 seconds for the logs dumping to complete.

        #The client is evicted, so unmount it.
        try:
            self.mount_a.umount_wait(require_clean=True, timeout=30)
        except:
            pass #continue with grepping the log

        eviction_log = f"Evicting (\(and blocklisting\) )?client session {mount_a_client_id} \(.+:.+/.+\)"
        search_range = "/^--- begin dump of recent events ---$/,/^--- end dump of recent events ---$/p"
        for info in infos:
            mds_id = info['name']
            try:
                remote = self.fs.mon_manager.find_remote('mds', mds_id)
                out = remote.run(args=["sed",
                                       "-n",
                                       "{0}".format(search_range),
                                       f"/var/log/ceph/{self.mount_a.cluster_name}-mds.{mds_id}.log"],
                                 stdout=StringIO(), timeout=30)
            except:
                continue #continue with the next info
            if out.stdout and re.search(eviction_log, out.stdout.getvalue().strip()):
                return
        self.assertTrue(False, "Failed to dump in-memory logs during client eviction")

    def test_dump_inmemory_log_on_missed_beacon_ack_from_monitors(self):
        """
        That the in-memory logs are dumped when the mds misses beacon ACKs from monitors.
        """
        self.fs.mds_asok(['config', 'set', 'debug_mds', '1/10'])
        self.fs.mds_asok(['config', 'set', 'mds_extraordinary_events_dump_interval', '1'])
        try:
            mons = json.loads(self.get_ceph_cmd_stdout('mon', 'dump', '-f', 'json'))['mons']
        except:
            self.assertTrue(False, "Error fetching monitors")

        #Freeze all monitors
        for mon in mons:
            mon_name = mon['name']
            log.info(f'Sending STOP to mon {mon_name}')
            self.fs.mon_manager.signal_mon(mon_name, 19)

        time.sleep(10) #wait for 10 seconds to get the in-memory logs dumped

        #Unfreeze all monitors
        for mon in mons:
            mon_name = mon['name']
            log.info(f'Sending CONT to mon {mon_name}')
            self.fs.mon_manager.signal_mon(mon_name, 18)

        missed_beacon_ack_log = "missed beacon ack from the monitors"
        search_range = "/^--- begin dump of recent events ---$/,/^--- end dump of recent events ---$/p"
        for info in self.fs.status().get_ranks(self.fs.id):
            mds_id = info['name']
            try:
                remote = self.fs.mon_manager.find_remote('mds', mds_id)
                out = remote.run(args=["sed",
                                       "-n",
                                       "{0}".format(search_range),
                                       f"/var/log/ceph/{self.mount_a.cluster_name}-mds.{mds_id}.log"],
                                 stdout=StringIO(), timeout=30)
            except:
                continue #continue with the next info
            if out.stdout and (missed_beacon_ack_log in out.stdout.getvalue().strip()):
                return
        self.assertTrue(False, "Failed to dump in-memory logs during missed beacon ack")

    def test_dump_inmemory_log_on_missed_internal_heartbeats(self):
        """
        That the in-memory logs are dumped when the mds misses internal heartbeats.
        """
        self.fs.mds_asok(['config', 'set', 'debug_mds', '1/10'])
        self.fs.mds_asok(['config', 'set', 'mds_heartbeat_grace', '1'])
        self.fs.mds_asok(['config', 'set', 'mds_extraordinary_events_dump_interval', '1'])
        try:
            mons = json.loads(self.get_ceph_cmd_stdout('mon', 'dump', '-f', 'json'))['mons']
        except:
            self.assertTrue(False, "Error fetching monitors")

        #Freeze all monitors
        for mon in mons:
            mon_name = mon['name']
            log.info(f'Sending STOP to mon {mon_name}')
            self.fs.mon_manager.signal_mon(mon_name, 19)

        time.sleep(10) #wait for 10 seconds to get the in-memory logs dumped

        #Unfreeze all monitors
        for mon in mons:
            mon_name = mon['name']
            log.info(f'Sending CONT to mon {mon_name}')
            self.fs.mon_manager.signal_mon(mon_name, 18)

        missed_internal_heartbeat_log = \
        "Skipping beacon heartbeat to monitors \(last acked .+s ago\); MDS internal heartbeat is not healthy!"
        search_range = "/^--- begin dump of recent events ---$/,/^--- end dump of recent events ---$/p"
        for info in self.fs.status().get_ranks(self.fs.id):
            mds_id = info['name']
            try:
                remote = self.fs.mon_manager.find_remote('mds', mds_id)
                out = remote.run(args=["sed",
                                       "-n",
                                       "{0}".format(search_range),
                                       f"/var/log/ceph/{self.mount_a.cluster_name}-mds.{mds_id}.log"],
                                 stdout=StringIO(), timeout=30)
            except:
                continue #continue with the next info
            if out.stdout and re.search(missed_internal_heartbeat_log, out.stdout.getvalue().strip()):
                return
        self.assertTrue(False, "Failed to dump in-memory logs during missed internal heartbeat")

    def _session_client_ls(self, cmd):
        mount_a_client_id = self.mount_a.get_global_id()
        info = self.fs.rank_asok(cmd)
        mount_a_mountpoint = self.mount_a.mountpoint
        mount_b_mountpoint = self.mount_b.mountpoint
        self.assertIsNotNone(info)
        for i in range(0, len(info)):
            self.assertIn(info[i]["client_metadata"]["mount_point"], 
                             [mount_a_mountpoint, mount_b_mountpoint])        
        info = self.fs.rank_asok(cmd + [f"id={mount_a_client_id}"])
        self.assertEqual(len(info), 1)
        self.assertEqual(info[0]["id"], mount_a_client_id)
        self.assertEqual(info[0]["client_metadata"]["mount_point"], mount_a_mountpoint)
        info = self.fs.rank_asok(cmd + ['--cap_dump'])
        for i in range(0, len(info)):
            self.assertIn("caps", info[i])

    def test_session_ls(self):
        self._session_client_ls(['session', 'ls'])

    def test_client_ls(self):
        self._session_client_ls(['client', 'ls'])

    def test_ceph_tell_for_unknown_cephname_type(self):
        with self.assertRaises(CommandFailedError) as ce:
            self.run_ceph_cmd('tell', 'cephfs.c', 'something')
        self.assertEqual(ce.exception.exitstatus, 1)


@classhook('_add_session_client_evictions')
class TestSessionClientEvict(CephFSTestCase):
    CLIENTS_REQUIRED = 3

    def _evict_without_filter(self, cmd):
        info_initial = self.fs.rank_asok(cmd + ['ls'])
        # without any filter or flags
        with self.assertRaises(CommandFailedError) as ce:
            self.fs.rank_asok(cmd + ['evict'])
        self.assertEqual(ce.exception.exitstatus, errno.EINVAL)
        # without any filter but with existing flag
        with self.assertRaises(CommandFailedError) as ce:
            self.fs.rank_asok(cmd + ['evict', '--help'])
        self.assertEqual(ce.exception.exitstatus, errno.EINVAL)
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), len(info_initial))
        # without any filter but with non-existing flag
        with self.assertRaises(CommandFailedError) as ce:
            self.fs.rank_asok(cmd + ['evict', '--foo'])
        self.assertEqual(ce.exception.exitstatus, errno.EINVAL)
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), len(info_initial))

    def _evict_with_id_zero(self, cmd):
        # with id=0
        with self.assertRaises(CommandFailedError) as ce:
            self.fs.rank_tell(cmd + ['evict', 'id=0'])
        self.assertEqual(ce.exception.exitstatus, errno.EINVAL)

    def _evict_with_invalid_id(self, cmd):
        info_initial = self.fs.rank_asok(cmd + ['ls'])
        # with invalid id
        self.fs.rank_tell(cmd + ['evict', 'id=1'])
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), len(info_initial)) # session list is status-quo

    def _evict_with_negative_id(self, cmd):
        info_initial = self.fs.rank_asok(cmd + ['ls'])
        # with negative id
        self.fs.rank_tell(cmd + ['evict', 'id=-9'])
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), len(info_initial)) # session list is status-quo

    def _evict_with_valid_id(self, cmd):
        info_initial = self.fs.rank_asok(cmd + ['ls'])
        mount_a_client_id = self.mount_a.get_global_id()
        # with a valid id
        self.fs.rank_asok(cmd + ['evict', f'id={mount_a_client_id}'])
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), len(info_initial) - 1) # client with id provided is evicted
        self.assertNotIn(mount_a_client_id, [val['id'] for val in info])

    def _evict_all_clients(self, cmd):
        # with id=* to evict all clients
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertGreater(len(info), 0)
        self.fs.rank_asok(cmd + ['evict', 'id=*'])
        info = self.fs.rank_asok(cmd + ['ls'])
        self.assertEqual(len(info), 0) # multiple clients are evicted
    
    @classmethod
    def _add_session_client_evictions(cls):
        tests = [
            "_evict_without_filter",
            "_evict_with_id_zero",
            "_evict_with_invalid_id",
            "_evict_with_negative_id",
            "_evict_with_valid_id",
            "_evict_all_clients",
        ]
        def create_test(t, cmd):
            def test(self):
                getattr(self, t)(cmd)
            return test
        for t in tests:
            setattr(cls, 'test_session' + t, create_test(t, ['session']))
            setattr(cls, 'test_client' + t, create_test(t, ['client']))

        
class TestCacheDrop(CephFSTestCase):
    CLIENTS_REQUIRED = 1

    def _run_drop_cache_cmd(self, timeout=None):
        result = None
        args = ["cache", "drop"]
        if timeout is not None:
            args.append(str(timeout))
        result = self.fs.rank_tell(args)
        return result

    def _setup(self, max_caps=20, threshold=400):
        # create some files
        self.mount_a.create_n_files("dc-dir/dc-file", 1000, sync=True)

        # Reduce this so the MDS doesn't rkcall the maximum for simple tests
        self.fs.rank_asok(['config', 'set', 'mds_recall_max_caps', str(max_caps)])
        self.fs.rank_asok(['config', 'set', 'mds_recall_max_decay_threshold', str(threshold)])

    def test_drop_cache_command(self):
        """
        Basic test for checking drop cache command.
        Confirm it halts without a timeout.
        Note that the cache size post trimming is not checked here.
        """
        mds_min_caps_per_client = int(self.fs.get_config("mds_min_caps_per_client"))
        self._setup()
        result = self._run_drop_cache_cmd()
        self.assertEqual(result['client_recall']['return_code'], 0)
        self.assertEqual(result['flush_journal']['return_code'], 0)
        # It should take at least 1 second
        self.assertGreater(result['duration'], 1)
        self.assertGreaterEqual(result['trim_cache']['trimmed'], 1000-2*mds_min_caps_per_client)

    def test_drop_cache_command_timeout(self):
        """
        Basic test for checking drop cache command.
        Confirm recall halts early via a timeout.
        Note that the cache size post trimming is not checked here.
        """
        self._setup()
        result = self._run_drop_cache_cmd(timeout=10)
        self.assertEqual(result['client_recall']['return_code'], -errno.ETIMEDOUT)
        self.assertEqual(result['flush_journal']['return_code'], 0)
        self.assertGreater(result['duration'], 10)
        self.assertGreaterEqual(result['trim_cache']['trimmed'], 100) # we did something, right?

    def test_drop_cache_command_dead_timeout(self):
        """
        Check drop cache command with non-responding client using tell
        interface. Note that the cache size post trimming is not checked
        here.
        """
        self._setup()
        self.mount_a.suspend_netns()
        # Note: recall is subject to the timeout. The journal flush will
        # be delayed due to the client being dead.
        result = self._run_drop_cache_cmd(timeout=5)
        self.assertEqual(result['client_recall']['return_code'], -errno.ETIMEDOUT)
        self.assertEqual(result['flush_journal']['return_code'], 0)
        self.assertGreater(result['duration'], 5)
        self.assertLess(result['duration'], 120)
        # Note: result['trim_cache']['trimmed'] may be >0 because dropping the
        # cache now causes the Locker to drive eviction of stale clients (a
        # stale session will be autoclosed at mdsmap['session_timeout']). The
        # particular operation causing this is journal flush which causes the
        # MDS to wait wait for cap revoke.
        #self.assertEqual(0, result['trim_cache']['trimmed'])
        self.mount_a.resume_netns()

    def test_drop_cache_command_dead(self):
        """
        Check drop cache command with non-responding client using tell
        interface. Note that the cache size post trimming is not checked
        here.
        """
        self._setup()
        self.mount_a.suspend_netns()
        result = self._run_drop_cache_cmd()
        self.assertEqual(result['client_recall']['return_code'], 0)
        self.assertEqual(result['flush_journal']['return_code'], 0)
        self.assertGreater(result['duration'], 5)
        self.assertLess(result['duration'], 120)
        # Note: result['trim_cache']['trimmed'] may be >0 because dropping the
        # cache now causes the Locker to drive eviction of stale clients (a
        # stale session will be autoclosed at mdsmap['session_timeout']). The
        # particular operation causing this is journal flush which causes the
        # MDS to wait wait for cap revoke.
        self.mount_a.resume_netns()

class TestSkipReplayInoTable(CephFSTestCase):
    MDSS_REQUIRED = 1
    CLIENTS_REQUIRED = 1

    def test_alloc_cinode_assert(self):
        """
        Test alloc CInode assert.

        See: https://tracker.ceph.com/issues/52280
        """

        # Create a directory and the mds will journal this and then crash
        self.mount_a.run_shell(["rm", "-rf", "test_alloc_ino"])
        self.mount_a.run_shell(["mkdir", "test_alloc_ino"])

        status = self.fs.status()
        rank0 = self.fs.get_rank(rank=0, status=status)

        self.fs.mds_asok(['config', 'set', 'mds_kill_after_journal_logs_flushed', "true"])
        # This will make the MDS crash, since we only have one MDS in the
        # cluster and without the "wait=False" it will stuck here forever.
        self.mount_a.run_shell(["mkdir", "test_alloc_ino/dir1"], wait=False)

        # sleep 10 seconds to make sure the journal logs are flushed and
        # the mds crashes
        time.sleep(10)

        # Now set the mds config to skip replaying the inotable
        self.fs.set_ceph_conf('mds', 'mds_inject_skip_replaying_inotable', True)
        self.fs.set_ceph_conf('mds', 'mds_wipe_sessions', True)

        self.fs.mds_restart()
        # sleep 5 seconds to make sure the mds tell command won't stuck
        time.sleep(5)
        self.fs.wait_for_daemons()

        self.delete_mds_coredump(rank0['name']);

        self.mount_a.run_shell(["mkdir", "test_alloc_ino/dir2"])

        ls_out = set(self.mount_a.ls("test_alloc_ino/"))
        self.assertEqual(ls_out, set({"dir1", "dir2"}))


class CapRevokeAnswerHelpers(object):
    """
    Helpers for the tests of mds_cap_revoke_ack_expedite.  mount_a sends a
    burst of cap updates that mds_inject_client_caps_delay keeps queued at
    the MDS, while mount_b needs caps that mount_a holds, so that mount_a's
    answer to the revoke decides how long mount_b waits.
    """
    NUM_FILES = 2000
    # time the MDS spends on each client cap message
    CAPS_DELAY = 0.003
    # Bytes of client messages queued at the MDS that count as a burst.  The
    # rest of the burst may still be on its way.  What waits for this much waits
    # for more than a second.
    QUEUED_BYTES = 100000
    # mds_cap_revoke_ack_expedite_extended
    EXTENDED = False
    # for directories
    _names = itertools.count()

    def setUp(self):
        super().setUp()
        # for all daemons, so that it survives a failover
        self.config_set('mds', 'mds_cap_revoke_ack_expedite_extended',
                        self.EXTENDED)
        if not isinstance(self.mount_a, FuseMount):
            self.skipTest("Requires ceph-fuse, which releases unwanted caps "
                          "in one burst after client_caps_release_delay")
        self.release_delay = float(self.mount_a.admin_socket(
            ['config', 'get', 'client_caps_release_delay'])
            ['client_caps_release_delay'])
        hard = int(self.mount_a.run_python(
            "import resource\n"
            "print(resource.getrlimit(resource.RLIMIT_NOFILE)[1])"))
        if hard < self.NUM_FILES + 64:
            self.skipTest(f"Requires a hard limit of {self.NUM_FILES + 64} "
                          f"open files, have {hard}")

    def tearDown(self):
        # the daemons outlive the test; put their config back
        for r in self.fs.get_ranks():
            for opt, val in (('mds_inject_client_caps_delay', '0'),
                             ('mds_cap_revoke_ack_expedite', 'true')):
                try:
                    self.fs.rank_asok(['config', 'set', opt, val],
                                      rank=r['rank'])
                except Exception as e:
                    log.warning(f"could not reset {opt} on rank "
                                f"{r['rank']}: {e}")
        super().tearDown()

    def _perf(self, rank=0):
        perf = self.perf_dump(rank=rank)
        queued = perf.get('throttle-msgr_dispatch_throttler-mds',
                          {}).get('val')
        return (perf['mds']['handle_client_caps'],
                perf['mds_cap_ack']['expedited'],
                perf['mds_cap_ack']['kept_in_order'], queued,
                perf['mds']['ceph_cap_op_revoke'])

    def _cap_ack(self, counter):
        return self.perf_dump()['mds_cap_ack'][counter]

    def _wait_nothing_on_record(self):
        """
        The MDS forgets what it has recorded about queued messages and
        revokes once they are handled or dropped.
        """
        with safe_while(sleep=2, tries=30,
                        action='wait for the records to go') as proceed:
            while proceed():
                if self._cap_ack('revokes') == 0 and \
                   self._cap_ack('queued_inodes') == 0:
                    break

    def _wait_caps_idle(self, rank=0):
        """Wait until the MDS has handled the queued client cap messages."""
        last = self._perf(rank)[0]
        with safe_while(sleep=2, tries=150,
                        action='wait for client cap messages') as proceed:
            while proceed():
                handled = self._perf(rank)[0]
                if handled == last:
                    return
                last = handled

    def _has_cap(self, issued, cap):
        """cap is a group and a letter in it, like 'Fw' in 'pAsxFsxcrwb'."""
        m = re.search(cap[0] + r'([a-z]+)', issued)
        return bool(m) and cap[1] in m.group(1)

    def _issued(self, mount, path, rank=0):
        ino = mount.path_to_ino(path)
        client_id = int(mount.get_global_id())
        inode = self.fs.rank_asok(['dump', 'inode', str(ino)], rank=rank)
        for cap in inode['client_caps']:
            if cap['client_id'] == client_id:
                return cap['issued']
        return ''

    def _make_burst_files(self):
        """mount_a creates the files of the burst and drops their caps."""
        self.mount_a.run_shell(['mkdir', '-p', 'burst'])
        self.mount_a.run_python(dedent(f"""
            import os
            d = os.path.join("{self.mount_a.hostfs_mntpt}", "burst")
            for i in range({self.NUM_FILES}):
                open(os.path.join(d, f"f{{i}}"), "w").close()
            """))
        # let the caps of the creates be released
        time.sleep(self.release_delay + 3)

    def _setup_shared(self, name, rank=0):
        """
        A directory where mount_a holds Fs, so that a create by mount_b
        needs a revoke from mount_a.
        """
        self.mount_a.run_shell(['mkdir', name])
        self.mount_b.run_shell(['stat', name])
        self.mount_a.run_shell(['ls', name])
        issued = self._issued(self.mount_a, name, rank)
        self.assertTrue(self._has_cap(issued, 'Fs'),
                        f"mount_a does not hold Fs on {name}: {issued}")

    def _start_burst(self, rank=0, delay=None):
        """
        mount_a opens all burst files and then closes them.  ceph-fuse
        sends a cap update for each close, at once or after
        client_caps_release_delay, and the injected delay keeps them queued
        at the MDS.  Returns the perf counters from before the burst.
        """
        self.fs.rank_asok(['config', 'set', 'mds_inject_client_caps_delay',
                           str(delay or self.CAPS_DELAY)], rank=rank)
        before = self._perf(rank)
        # all files are open at once, so that the closes and their cap
        # updates come in one burst
        self.mount_a.run_python(dedent(f"""
            import os, resource
            hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]
            resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
            d = os.path.join("{self.mount_a.hostfs_mntpt}", "burst")
            fds = [os.open(os.path.join(d, f"f{{i}}"), os.O_RDWR)
                   for i in range({self.NUM_FILES})]
            for fd in fds:
                os.close(fd)
            """))

        # wait until the MDS works on the burst and the rest of it is queued
        # ceph-fuse sends some of the updates at once and the rest after
        # client_caps_release_delay: wait until the MDS has a real queue
        with safe_while(sleep=0.2, tries=int(self.release_delay * 20) + 100,
                        action='wait for the cap burst') as proceed:
            while proceed():
                handled, _, _, queued, _ = self._perf(rank)
                if handled - before[0] >= 20 and \
                   (queued is None or queued >= self.QUEUED_BYTES):
                    break
        log.info(f"cap burst started: handled {handled - before[0]}, "
                 f"queued {queued} bytes")
        return before

    def _end_burst(self, before, rank=0):
        """
        Wait until the burst is handled and remove the delay.  Returns how
        many cap messages the MDS handled, how many answers it moved ahead
        and how many it kept in order since `before`.
        """
        self._wait_caps_idle(rank)
        self.fs.rank_asok(['config', 'set', 'mds_inject_client_caps_delay',
                           '0'], rank=rank)
        after = self._perf(rank)
        return tuple(after[i] - before[i] for i in range(3))

    def _create_wait(self, expedite, set_during_burst=False):
        """
        Let mount_a send a burst of cap updates, then time a create by
        mount_b in a directory where mount_a holds Fs.  The option is set
        before the burst, or while it is queued.  Returns the time the
        create took, the answers the MDS moved ahead and the number of cap
        messages it handled.
        """
        shared = f"shared_{next(self._names)}"
        self._setup_shared(shared)
        option = ['config', 'set', 'mds_cap_revoke_ack_expedite',
                  str(expedite).lower()]
        if not set_during_burst:
            self.fs.rank_asok(option)
        self._wait_caps_idle()
        before = self._start_burst()
        if set_during_burst:
            self.fs.rank_asok(option)
        # answers moved ahead are counted from here, with the option in
        # effect; the burst itself can cause revokes and answers before
        switched = self._perf()

        t0 = time.time()
        self.mount_b.run_shell(['touch', f'{shared}/new'])
        waited = time.time() - t0
        self.assertGreater(self._perf()[4], switched[4],
                           "the create needed no revoke")

        burst, _, kept = self._end_burst(before)
        expedited = self._perf()[1] - switched[1]
        log.info(f"expedite={expedite}: create waited {waited:.2f}s, "
                 f"{expedited} answers moved ahead, {kept} kept in order, "
                 f"{burst} cap messages")
        return waited, expedited, burst

    def _set_extended(self, extended, rank=0):
        self.fs.rank_asok(['config', 'set',
                           'mds_cap_revoke_ack_expedite_extended',
                           str(extended).lower()], rank=rank)

    def _pin(self, mount, path, rank):
        mount.run_python(dedent(f"""
            import os
            os.setxattr(os.path.join("{mount.hostfs_mntpt}", "{path}"),
                        "ceph.dir.pin", b"{rank}")
            """))

    def _wait_auth(self, path, rank, timeout=120):
        """Wait until rank is the authority of the subtree at path."""
        with safe_while(sleep=2, tries=timeout // 2,
                        action=f'wait for {path} on rank {rank}') as proceed:
            while proceed():
                for s in self.fs.rank_asok(['get', 'subtrees'], rank=rank):
                    if s['dir']['path'] == path and s['auth_first'] == rank:
                        return


class CapRevokeAnswerTests(CapRevokeAnswerHelpers):
    """
    What is the same with the basic and with the extended rules.
    """
    CLIENTS_REQUIRED = 2

    def test_revoke_answer_overtakes_cap_burst(self):
        self._make_burst_files()

        slow, expedited, burst = self._create_wait(expedite=False)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertEqual(expedited, 0)
        # the create waits for mount_a's answer behind the burst
        self.assertGreater(slow, 1.0)

        fast, expedited, burst = self._create_wait(expedite=True)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertGreater(expedited, 0)
        self.assertLess(fast, slow / 3)

    def test_option_toggle_during_burst(self):
        """
        mds_cap_revoke_ack_expedite can be changed while a burst is queued;
        the next answer follows the new setting.
        """
        self._make_burst_files()

        slow, expedited, burst = self._create_wait(expedite=False,
                                                   set_during_burst=True)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertEqual(expedited, 0)
        self.assertGreater(slow, 1.0)

        fast, expedited, burst = self._create_wait(expedite=True,
                                                   set_during_burst=True)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertGreater(expedited, 0)
        self.assertLess(fast, slow / 3)

    def test_renewal_moves_ahead_of_burst(self):
        """
        A session renewal queued behind the burst lets mount_a's caps go
        stale on its side after mds_session_timeout, so that even a stat
        of its own file waits for the burst.  With the option on the
        renewal is handled ahead of the burst and the stat stays local.
        """
        timeout = float(self.fs.get_var('session_timeout'))
        self._make_burst_files()
        self.mount_a.run_shell(['mkdir', 'mine'])
        self.mount_a.write_file('mine/f', 'x')
        for expedite in (False, True):
            self.fs.rank_asok(['config', 'set', 'mds_cap_revoke_ack_expedite',
                               str(expedite).lower()])
            self._wait_caps_idle()
            renewals = self.perf_dump()['mds_cap_ack']['renewals_expedited']
            # the burst outlasts the session timeout
            before = self._start_burst(delay=(timeout + 20) / self.NUM_FILES)
            time.sleep(timeout + 5)

            t0 = time.time()
            self.mount_a.run_shell(['stat', 'mine/f'])
            waited = time.time() - t0

            burst, _, _ = self._end_burst(before)
            renewals = self.perf_dump()['mds_cap_ack']['renewals_expedited'] \
                - renewals
            log.info(f"expedite={expedite}: stat by mount_a waited "
                     f"{waited:.2f}s, {renewals} renewals moved ahead, "
                     f"{burst} cap messages")
            self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
            if expedite:
                self.assertGreater(renewals, 0)
                self.assertLess(waited, 2.0)
            else:
                self.assertEqual(renewals, 0)
                self.assertGreater(waited, 5.0)

    def _wait_request_queued(self, process, op):
        """Wait until mount_a has sent the request of this process."""
        with safe_while(sleep=0.1, tries=100,
                        action=f'wait for the {op} request') as proceed:
            while proceed():
                self.assertFalse(process.finished,
                                 f"the {op} did not wait for the burst")
                requests = self.mount_a.admin_socket(['mds_requests'])
                if requests.get('request', {}).get('op') == op:
                    break

    def _setxattr_behind_burst(self):
        """
        A request of mount_a about the directory is queued behind its burst
        when the revoke arrives, and mount_b waits for the answer with a
        create.  Returns how long it waits, whether the request was handled
        by then, and how many answers of mount_a were kept in order.
        """
        self._make_burst_files()
        self._setup_shared('shared')
        self._wait_caps_idle()
        before = self._start_burst()
        # setxattr is a request to the MDS; it gives up Xs, not Fs
        setxattr = self.mount_a._run_python(dedent(f"""
            import os
            os.setxattr(os.path.join("{self.mount_a.hostfs_mntpt}", "shared"),
                        "user.burst", b"1")
            """))
        self._wait_request_queued(setxattr, 'setxattr')

        revokes = self._perf()[4]
        t0 = time.time()
        self.mount_b.run_shell(['touch', 'shared/new'])
        waited = time.time() - t0
        handled = setxattr.finished
        self.assertGreater(self._perf()[4], revokes,
                           "the create needed no revoke")
        setxattr.wait()

        burst, expedited, kept = self._end_burst(before)
        log.info(f"create waited {waited:.2f}s, {expedited} answers moved "
                 f"ahead, {kept} kept in order, {burst} cap messages")
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        # whatever the order was, both changes are there
        self.assertEqual(['new'], self.mount_a.ls('shared'))
        self.assertEqual('1', self.mount_b.run_python(dedent(f"""
            import os
            print(os.getxattr(os.path.join("{self.mount_b.hostfs_mntpt}",
                                           "shared"), "user.burst").decode())
            """)))
        return waited, handled, kept

    def _chmod_behind_burst(self, extended=None, fsync=False):
        """
        mount_a answers a revoke with a flush of dirty metadata, and mount_b
        waits for it with a stat.  If extended is given, the option is set to
        it when the burst is queued.  With fsync, mount_a has flushed the
        change before, and that is still queued.  Returns how long mount_b
        waits, and how many answers of mount_a were moved ahead and kept in
        order.
        """
        self._make_burst_files()
        dirty = f"dirty_{next(self._names)}"
        self.mount_a.run_shell(['mkdir', dirty])
        # mount_a keeps the file open, so that ceph-fuse keeps its caps
        holder = self.mount_a._run_python(dedent(f"""
            import os, time
            p = os.path.join("{self.mount_a.hostfs_mntpt}", "{dirty}", "f")
            fd = os.open(p, os.O_CREAT | os.O_RDWR, 0o644)
            os.write(fd, b"x")
            while True:
                time.sleep(1)
            """))
        self.mount_a.background_procs.append(holder)
        with safe_while(sleep=1, tries=30, action='wait for Ax') as proceed:
            while proceed():
                if self.mount_a.run_shell(['test', '-e', f'{dirty}/f'],
                                          check_status=False).exitstatus == 0 \
                   and self._has_cap(self._issued(self.mount_a, f'{dirty}/f'),
                                     'Ax'):
                    break
        # let ceph-fuse flush what the create and the write left dirty
        time.sleep(self.release_delay + 1)
        self._wait_caps_idle()
        before = self._start_burst()
        # ceph-fuse changes the mode under its Ax and holds it as dirty
        # until the MDS asks for the cap: the answer carries the flush
        self.mount_a.run_shell(['chmod', '640', f'{dirty}/f'])
        if extended is not None:
            self._set_extended(extended)
        if fsync:
            # Its flush has the sync flag.  ceph-fuse flushes what is dirty when
            # the file is opened, so change the mode once more.
            fsync = self.mount_a._run_python(dedent(f"""
                import os
                p = os.path.join("{self.mount_a.hostfs_mntpt}", "{dirty}", "f")
                fd = os.open(p, os.O_RDWR)
                os.fchmod(fd, 0o640)
                os.fsync(fd)
                """))
            time.sleep(0.5)
            self.assertFalse(fsync.finished, "the fsync did not wait")

        revokes = self._perf()[4]
        t0 = time.time()
        mode = self.mount_b.run_shell(['stat', '-c', '%a', f'{dirty}/f']
                                      ).stdout.getvalue().strip()
        waited = time.time() - t0
        self.assertGreater(self._perf()[4], revokes,
                           "the stat needed no revoke")

        burst, expedited, kept = self._end_burst(before)
        if fsync:
            fsync.wait()
        self.mount_a.kill_background(holder)
        log.info(f"stat waited {waited:.2f}s, {expedited} answers moved "
                 f"ahead, {kept} kept in order, {burst} cap messages")
        # mount_b sees what mount_a changed
        self.assertEqual(mode, '640')
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        return waited, expedited, kept

    def test_failover_with_queued_burst(self):
        """
        The MDS fails while mount_a's burst is queued and mount_b waits for
        mount_a's answer to a revoke.  The create finishes on the new MDS,
        which moves answers ahead like the old one.
        """
        self._make_burst_files()
        self._setup_shared('shared')
        self._wait_caps_idle()
        before = self._start_burst()
        touch = self.mount_b.run_shell(['touch', 'shared/new'], wait=False)

        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        touch.wait()
        self.assertIn('new', self.mount_a.ls('shared'))
        self.mount_b.run_shell(['touch', 'shared/new2'])
        self.assertIn('new2', self.mount_a.ls('shared'))

        self._wait_caps_idle()
        fast, expedited, burst = self._create_wait(expedite=True)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertGreater(expedited, 0)
        self.assertLess(fast, 1.0)

    def test_evicted_client_with_queued_burst(self):
        """
        mount_a is evicted while its burst is queued and mount_b waits for
        its answer to a revoke.  The create finishes, and a new session of
        mount_a gets its answers moved ahead again.
        """
        self._make_burst_files()
        self._setup_shared('shared')
        self._wait_caps_idle()
        a_id = self.mount_a.get_global_id()
        before = self._start_burst()
        touch = self.mount_b.run_shell(['touch', 'shared/new'], wait=False)

        self.fs.rank_asok(['session', 'evict', str(a_id)])
        touch.wait()
        self.wait_until_evicted(a_id)
        self._end_burst(before)
        self._wait_nothing_on_record()
        self.mount_a.umount_wait(force=True)
        self.mount_a.mount_wait()
        self.assertIn('new', self.mount_a.ls('shared'))

        fast, expedited, burst = self._create_wait(expedite=True)
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertGreater(expedited, 0)
        self.assertLess(fast, 1.0)


class TestCapRevokeAnswer(CapRevokeAnswerTests, CephFSTestCase):

    def test_earlier_request_for_same_inode_keeps_order(self):
        """
        The answer must not overtake a queued request about the same
        directory, so that the MDS sees both in order.
        """
        waited, _, kept = self._setxattr_behind_burst()
        self.assertGreaterEqual(kept, 1, "no answer kept in order")
        self.assertGreater(waited, 1.0)

    def test_flush_answer_keeps_order(self):
        """
        A revoke answer that flushes dirty metadata is not moved ahead: it
        stays behind mount_a's burst.
        """
        waited, _, kept = self._chmod_behind_burst()
        self.assertGreaterEqual(kept, 1, "no answer kept in order")
        # the flush waited for the burst
        self.assertGreater(waited, 1.0)


class TestCapRevokeAnswerExtended(CapRevokeAnswerTests, CephFSTestCase):
    """
    With mds_cap_revoke_ack_expedite_extended the MDS handles all of what
    mount_a has queued about the inode before the rest of the burst.
    """
    EXTENDED = True

    def test_answer_overtakes_own_request(self):
        """
        The answer does not wait for a request of mount_a that is queued
        before it, although both are about the same directory.
        """
        waited, handled, _ = self._setxattr_behind_burst()
        self.assertFalse(handled, "the request was not queued any more")
        self.assertLess(waited, 2.0)

    def test_flush_answer_overtakes_burst(self):
        flushes = self._cap_ack('flushes_expedited')
        waited, expedited, _ = self._chmod_behind_burst()
        self.assertGreater(expedited, 0)
        self.assertGreater(self._cap_ack('flushes_expedited'), flushes)
        self.assertLess(waited, 2.0)

    def test_answer_behind_fsync_overtakes_burst(self):
        """
        The answer follows a flush that is queued because of an fsync() of
        mount_a.  The MDS handles both ahead of the burst.
        """
        flushes = self._cap_ack('flushes_expedited')
        waited, _, _ = self._chmod_behind_burst(fsync=True)
        self.assertGreater(self._cap_ack('flushes_expedited'), flushes)
        self.assertLess(waited, 2.0)

    def test_release_in_request_overtakes_burst(self):
        """
        mount_a gives up Ls on a file with a rename that is queued behind its
        burst.  ceph-fuse sends no other answer when the MDS revokes that cap
        for a link by mount_b, so the MDS has to handle the release before the
        rename.
        """
        self._make_burst_files()
        self.mount_a.run_shell(['mkdir', 'links'])
        self.mount_a.write_file('links/f', 'x')
        # both have it cached
        self.mount_b.run_shell(['stat', 'links/f'])
        self.mount_a.run_shell(['stat', 'links/f'])
        self._wait_caps_idle()
        self.assertTrue(self._has_cap(self._issued(self.mount_a, 'links/f'),
                                      'Ls'))
        releases = self._cap_ack('request_releases_expedited')
        before = self._start_burst()
        rename = self.mount_a._run_python(dedent(f"""
            import os
            d = os.path.join("{self.mount_a.hostfs_mntpt}", "links")
            os.rename(os.path.join(d, "f"), os.path.join(d, "g"))
            """))
        self._wait_request_queued(rename, 'rename')

        t0 = time.time()
        self.mount_b.run_shell(['ln', 'links/f', 'links/h'])
        waited = time.time() - t0
        renamed = rename.finished
        rename.wait()
        burst, _, _ = self._end_burst(before)
        releases = self._cap_ack('request_releases_expedited') - releases
        log.info(f"link waited {waited:.2f}s, {releases} releases in requests "
                 f"handled early, {burst} cap messages")
        self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
        self.assertFalse(renamed, "the rename was not queued any more")
        self.assertGreater(releases, 0)
        self.assertLess(waited, 2.0)
        for mount in (self.mount_a, self.mount_b):
            self.assertEqual(['g', 'h'], sorted(mount.ls('links')))

    def test_nothing_is_left_behind(self):
        self._make_burst_files()
        for _ in range(3):
            self._create_wait(expedite=True)
        self._wait_nothing_on_record()

    def test_extended_option_toggle_during_burst(self):
        """
        The option can be changed while a burst is queued, and the next
        answer follows the new setting.
        """
        for extended in (True, False):
            self._set_extended(not extended)
            waited, _, _ = self._chmod_behind_burst(extended)
            if extended:
                self.assertLess(waited, 2.0)
            else:
                self.assertGreater(waited, 1.0)
            # that does not change what the basic rules do
            fast, expedited, burst = self._create_wait(expedite=True)
            self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
            self.assertGreater(expedited, 0)
            self.assertLess(fast, 2.0)


class TestCapRevokeAnswerMultiMDS(CapRevokeAnswerHelpers, CephFSTestCase):
    CLIENTS_REQUIRED = 2
    MDSS_REQUIRED = 2

    def test_export_with_pending_revoke(self):
        """
        The directory where mount_a holds Fs is moved to another rank while
        mount_b waits for mount_a's answer to a revoke and mount_a's burst
        is queued.  With the answers kept in order and with them moved
        ahead, the create finishes and both ranks stay active.
        """
        self.fs.set_max_mds(2)
        self.fs.wait_for_daemons()
        self._make_burst_files()
        self._pin(self.mount_b, 'burst', 0)
        self._wait_auth('/burst', 0)

        for expedite in (False, True):
            shared = f"shared_{'on' if expedite else 'off'}"
            self._setup_shared(shared)
            self._pin(self.mount_b, shared, 0)
            self._wait_auth(f'/{shared}', 0)
            self.fs.rank_asok(['config', 'set', 'mds_cap_revoke_ack_expedite',
                               str(expedite).lower()], rank=0)
            self._wait_caps_idle()
            before = self._start_burst()
            touch = self.mount_b.run_shell(['touch', f'{shared}/new'],
                                           wait=False)
            time.sleep(0.5)
            self._pin(self.mount_b, shared, 1)
            touch.wait()
            self._wait_auth(f'/{shared}', 1)

            burst, expedited, kept = self._end_burst(before)
            log.info(f"expedite={expedite}: {expedited} answers moved "
                     f"ahead, {kept} kept in order, {burst} cap messages")
            self.assertGreater(burst, self.NUM_FILES // 4, "no cap burst")
            self.assertGreater(expedited + kept, 0, "no answer seen")
            if not expedite:
                self.assertEqual(expedited, 0)
            self.assertIn('new', self.mount_a.ls(shared))
            self.mount_a.run_shell(['touch', f'{shared}/new_a'])
            self.assertIn('new_a', self.mount_b.ls(shared))
            self.assertEqual(len(self.fs.get_active_names()), 2)


class TestCapRevokeAnswerMultiMDSExtended(TestCapRevokeAnswerMultiMDS):
    EXTENDED = True
