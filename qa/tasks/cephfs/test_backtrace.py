
import os
import time
from textwrap import dedent

from tasks.cephfs.cephfs_test_case import CephFSTestCase
from tasks.cephfs.filesystem import ObjectNotFound

class TestBacktrace(CephFSTestCase):
    def test_backtrace(self):
        """
        That the 'parent' 'layout' and 'symlink' xattrs on the head objects of files
        are updated correctly.
        """

        old_data_pool_name = self.fs.get_data_pool_name()
        old_pool_id = self.fs.get_data_pool_id()

        # Not enabling symlink recovery option should not store symlink xattr
        self.config_set('mds', 'mds_symlink_recovery', 'false')
        self.mount_a.run_shell(["mkdir", "sym_dir0"])
        self.mount_a.run_shell(["touch", "sym_dir0/file1"])
        self.mount_a.run_shell(["ln", "-s", "sym_dir0/file1", "sym_dir0/symlink_file1"])
        file_ino = self.mount_a.path_to_ino("sym_dir0/symlink_file1", follow_symlinks=False)

        self.fs.mds_asok(["flush", "journal"])
        with self.assertRaises(ObjectNotFound):
            self.fs.read_symlink(file_ino)

        # Enabling symlink recovery option should store symlink xattr for symlinks
        self.config_set('mds', 'mds_symlink_recovery', 'true')
        self.mount_a.run_shell(["mkdir", "sym_dir"])
        self.mount_a.run_shell(["touch", "sym_dir/file1"])
        self.mount_a.run_shell(["ln", "-s", "./file1", "sym_dir/symlink_file1"])
        file_ino = self.mount_a.path_to_ino("sym_dir/symlink_file1", follow_symlinks=False)

        self.fs.mds_asok(["flush", "journal"])
        symlink = self.fs.read_symlink(file_ino)
        self.assertEqual(symlink, {
            "s" : "./file1",
            })

        # Create a file for subsequent checks
        self.mount_a.run_shell(["mkdir", "parent_a"])
        self.mount_a.run_shell(["touch", "parent_a/alpha"])
        file_ino = self.mount_a.path_to_ino("parent_a/alpha")

        # That backtrace and layout are written after initial flush
        self.fs.mds_asok(["flush", "journal"])
        backtrace = self.fs.read_backtrace(file_ino)
        self.assertEqual(['alpha', 'parent_a'], [a['dname'] for a in backtrace['ancestors']])
        layout = self.fs.read_layout(file_ino)
        self.assertDictEqual(layout, {
            "stripe_unit": 4194304,
            "stripe_count": 1,
            "object_size": 4194304,
            "pool_id": old_pool_id,
            "pool_ns": "",
        })
        self.assertEqual(backtrace['pool'], old_pool_id)

        # That backtrace is written after parentage changes
        self.mount_a.run_shell(["mkdir", "parent_b"])
        self.mount_a.run_shell(["mv", "parent_a/alpha", "parent_b/alpha"])

        self.fs.mds_asok(["flush", "journal"])
        backtrace = self.fs.read_backtrace(file_ino)
        self.assertEqual(['alpha', 'parent_b'], [a['dname'] for a in backtrace['ancestors']])

        # Create a new data pool
        new_pool_name = "data_new"
        new_pool_id = self.fs.add_data_pool(new_pool_name)

        # That an object which has switched pools gets its backtrace updated
        self.mount_a.setfattr("./parent_b/alpha",
                              "ceph.file.layout.pool", new_pool_name)
        self.fs.mds_asok(["flush", "journal"])
        backtrace_old_pool = self.fs.read_backtrace(file_ino, pool=old_data_pool_name)
        self.assertEqual(backtrace_old_pool['pool'], new_pool_id)
        backtrace_new_pool = self.fs.read_backtrace(file_ino, pool=new_pool_name)
        self.assertEqual(backtrace_new_pool['pool'], new_pool_id)
        new_pool_layout = self.fs.read_layout(file_ino, pool=new_pool_name)
        self.assertEqual(new_pool_layout['pool_id'], new_pool_id)
        self.assertEqual(new_pool_layout['pool_ns'], '')

        # That subsequent linkage changes are only written to new pool backtrace
        self.mount_a.run_shell(["mkdir", "parent_c"])
        self.mount_a.run_shell(["mv", "parent_b/alpha", "parent_c/alpha"])
        self.fs.mds_asok(["flush", "journal"])
        backtrace_old_pool = self.fs.read_backtrace(file_ino, pool=old_data_pool_name)
        self.assertEqual(['alpha', 'parent_b'], [a['dname'] for a in backtrace_old_pool['ancestors']])
        backtrace_new_pool = self.fs.read_backtrace(file_ino, pool=new_pool_name)
        self.assertEqual(['alpha', 'parent_c'], [a['dname'] for a in backtrace_new_pool['ancestors']])

        # That layout is written to new pool after change to other field in layout
        self.mount_a.setfattr("./parent_c/alpha",
                              "ceph.file.layout.object_size", "8388608")

        self.fs.mds_asok(["flush", "journal"])
        new_pool_layout = self.fs.read_layout(file_ino, pool=new_pool_name)
        self.assertEqual(new_pool_layout['object_size'], 8388608)

        # ...but not to the old pool: the old pool's backtrace points to the new pool, and that's enough,
        # we don't update the layout in all the old pools whenever it changes
        old_pool_layout = self.fs.read_layout(file_ino, pool=old_data_pool_name)
        self.assertEqual(old_pool_layout['object_size'], 4194304)

    def test_backtrace_does_not_change_mtime(self):
        """
        That a file keeps its mtime when the MDS fails after it has stored the
        backtrace, and the client that has the file open does not come back.
        The MDS takes the mtime from the data objects then.
        """
        self.config_set('mds', 'mds_reconnect_timeout', '5')
        path = os.path.join(self.mount_a.hostfs_mntpt, "file")
        p = self.mount_a._run_python(dedent(f"""
            import os, time
            with open("{path}", "w") as f:
                f.write("content")
                f.flush()
                os.fsync(f.fileno())
                while True:
                    time.sleep(1)
            """))
        self.mount_a.background_procs.append(p)
        self.mount_a.wait_for_visible("file")
        time.sleep(1)
        mtime = self.mount_a.stat("file")["st_mtime"]
        file_ino = self.mount_a.path_to_ino("file")

        time.sleep(3)
        self.fs.mds_asok(["flush", "journal"])
        backtrace = self.fs.read_backtrace(file_ino)
        self.assertEqual(['file'], [a['dname'] for a in backtrace['ancestors']])

        self.mount_a.kill()
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        self.mount_a.kill_cleanup()
        self.mount_a.mount_wait()
        self.assertEqual(self.mount_a.stat("file")["st_mtime"], mtime)

    def test_backtrace_after_rename_with_snapshot_and_failover(self):
        """
        That the backtrace of a renamed file is right after the MDS has failed.
        The copy of the file for a snapshot is still at the old place. When the
        journal has been replayed, this place must not be stored.
        """
        # The rename has to be the last change of the file before the snapshot,
        # so the client must not have anything to flush for it.
        self.mount_a.run_shell_payload(
            "mkdir -p dir/sub other; echo x > dir/sub/file; sync dir/sub/file")
        self.mount_a.run_shell(["mv", "dir/sub/file", "dir/sub/old"])
        file_ino = self.mount_a.path_to_ino("dir/sub/old")
        self.mount_a.run_shell(["mkdir", "dir/.snap/s1"])

        # The rename is the first event in a new segment of the journal. So it
        # has the path to "sub", and "dir" with the new place comes first.
        self.fs.mds_asok(["flush", "journal"])
        backtrace = self.fs.read_backtrace(file_ino)
        self.assertEqual(['old', 'sub', 'dir'], [a['dname'] for a in backtrace['ancestors']])
        self.mount_a.run_shell(["mv", "dir/sub/old", "dir/new"])
        self.mount_a.run_shell(["ln", "dir/new", "other/link"])
        self.mount_a.run_shell(["sync", "dir/new"])

        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        self.fs.mds_asok(["flush", "journal"])
        backtrace = self.fs.read_backtrace(file_ino)
        self.assertEqual(['new', 'dir'], [a['dname'] for a in backtrace['ancestors']])

        # An MDS that does not have the file in its cache needs the backtrace to
        # find it for the hard link.
        self.mount_a.umount_wait()
        self.fs.rank_fail()
        self.fs.wait_for_daemons()
        self.mount_a.mount_wait()
        self.assertEqual(self.mount_a.stat("other/link")["st_ino"], file_ino)
        self.assertEqual(self.mount_a.run_shell(["cat", "dir/.snap/s1/sub/old"]).stdout.getvalue().strip(), "x")

        self.mount_a.run_shell(["rmdir", "dir/.snap/s1"])

    def test_backtrace_flush_on_deleted_data_pool(self):
        """
        that the MDS does not go read-only when handling backtrace update errors
        when backtrace updates are batched and flushed to RADOS (during journal trim)
        and some of the pool have been removed.
        """
        data_pool = self.fs.get_data_pool_name()
        extra_data_pool_name_1 = data_pool + '_extra1'
        self.fs.add_data_pool(extra_data_pool_name_1)

        self.mount_a.run_shell(["mkdir", "dir_x"])
        self.mount_a.setfattr("dir_x", "ceph.dir.layout.pool", extra_data_pool_name_1)
        self.mount_a.run_shell(["touch", "dir_x/file_x"])
        self.fs.flush()

        extra_data_pool_name_2 = data_pool + '_extra2'
        self.fs.add_data_pool(extra_data_pool_name_2)
        self.mount_a.setfattr("dir_x/file_x", "ceph.file.layout.pool", extra_data_pool_name_2)
        self.mount_a.run_shell(["setfattr", "-x", "ceph.dir.layout", "dir_x"])
        self.run_ceph_cmd("fs", "rm_data_pool", self.fs.name, extra_data_pool_name_1)
        self.fs.flush()

        # quick test to check if the mds has handled backtrace update failure
        # on the deleted data pool without going read-only.
        self.mount_a.run_shell(["mkdir", "dir_y"])


class TestBacktraceMultiMDS(CephFSTestCase):
    # two active ranks and a standby that takes over the failed one
    MDSS_REQUIRED = 3

    def test_backtrace_in_default_pool_after_cross_rank_rename(self):
        """
        That a new file in another data pool than the default one, renamed
        to a directory of another rank before its backtrace is stored, has
        its backtrace in the default pool after the importing rank failed.

        The rank that created the file forgets about the backtrace when it
        exports the inode. The importer takes that over, but all that its
        journal has for the inode is the rename.
        """
        nfiles = 5
        self.fs.set_max_mds(2)
        self.fs.wait_for_daemons()
        default_pool = self.fs.get_data_pool_name()
        pool = default_pool + '_second'
        pool_id = self.fs.add_data_pool(pool)

        # r1 is not empty: an empty directory is exported straight back
        self.mount_a.run_shell_payload("mkdir r0 r1 links; touch r1/x")
        self.mount_a.setfattr("r0", "ceph.dir.pin", "0")
        self.mount_a.setfattr("r1", "ceph.dir.pin", "1")
        self.mount_a.setfattr("r0", "ceph.dir.layout.pool", pool)
        self._wait_subtrees([('/r1', 1)], status=self.fs.status(), rank=1,
                            path='/r1', timeout=90)

        self.mount_a.run_shell_payload(f"""
for i in $(seq 1 {nfiles}); do echo data$i > r0/$i; done
for i in $(seq 1 {nfiles}); do mv r0/$i r1/$i; ln r1/$i links/$i; done
""")
        inos = [self.mount_a.path_to_ino(f"r1/{i}")
                for i in range(1, nfiles + 1)]

        # Let rank 1 journal the renames; their segment is far from expiring.
        # A rename that is not safe yet would be sent again by the client
        # after the failover, which is not the case that is tested here.
        time.sleep(10)
        self.fs.rank_fail(rank=1)
        self.fs.wait_for_daemons()

        for r in self.fs.get_ranks():
            self.fs.rank_asok(["flush", "journal"], rank=r['rank'])
        for ino in inos:
            backtrace = self.fs.read_backtrace(ino, pool=pool)
            self.assertEqual(backtrace['pool'], pool_id)
            backtrace = self.fs.read_backtrace(ino, pool=default_pool)
            self.assertEqual(backtrace['pool'], pool_id)

        # The other links need that when the inode is not in the cache.
        self.mount_a.umount_wait()
        self.fs.fail()
        self.fs.set_joinable()
        self.fs.wait_for_daemons()
        self.mount_a.mount_wait()
        for i in range(1, nfiles + 1):
            self.assertEqual(self.mount_a.read_file(f"links/{i}"), f"data{i}")
