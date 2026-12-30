"""Offline fictional fault checks for archive publication and restoration.

These exercise observable file results, including failures on both sides of
publication. No actual conversation, provider, or external storage is used.
"""
import errno
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import fc_journal_archive as reader
from test_fc_journal_archive import fixture


class PublicationFailureTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.source = self.root / "source"
        self.source.mkdir(mode=0o700)
        records, arena, _, _ = fixture()
        self.original = dict(zip(reader.FILES, (b"".join(records), arena)))
        for name, data in self.original.items():
            (self.source / name).write_bytes(data)
        self.archive = self.root / "fictional.zip"
        self.destination = self.root / "restored"

    def assert_no_staging(self):
        self.assertEqual(
            [p.name for p in self.root.iterdir()
             if p.name.startswith((".fc-archive-", ".fc-restore-"))], [])

    def assert_pair(self, directory):
        for name, expected in self.original.items():
            self.assertEqual((directory / name).read_bytes(), expected)

    def test_failed_second_restore_copy_has_no_visible_partial_destination(self):
        reader.backup(self.source, self.archive)
        original_archive = self.archive.read_bytes()
        real_transfer = reader.transfer
        copies = 0

        def interrupted_copy(src, dest=None):
            nonlocal copies
            if dest is not None:
                self.assertFalse(self.destination.exists(),
                                 "final directory became visible before validated copy")
                copies += 1
                if copies == 2:
                    dest.write(b"fictional partial copy")
                    raise OSError(errno.ENOSPC, "fictional full disk")
            return real_transfer(src, dest)

        with mock.patch.object(reader, "transfer", side_effect=interrupted_copy):
            with self.assertRaises(OSError):
                reader.restore(self.archive, self.destination)
        self.assertEqual(copies, 2)
        self.assertFalse(self.destination.exists())
        self.assertEqual(self.archive.read_bytes(), original_archive)
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_source_change_during_backup_prevents_publication(self):
        real_transfer = reader.transfer
        changed = False

        def copy_then_change(src, dest=None):
            nonlocal changed
            result = real_transfer(src, dest)
            if dest is not None and not changed:
                changed = True
                with (self.source / "history.events").open("ab") as out:
                    out.write(b"fictional concurrent append")
            return result

        with mock.patch.object(reader, "transfer", side_effect=copy_then_change):
            with self.assertRaises(reader.Invalid):
                reader.backup(self.source, self.archive)
        self.assertTrue(changed)
        self.assertFalse(self.archive.exists())
        self.assertEqual((self.source / "responses.arena").read_bytes(),
                         self.original["responses.arena"])
        self.assertEqual((self.source / "history.events").read_bytes(),
                         self.original["history.events"] + b"fictional concurrent append")
        self.assert_no_staging()

    def test_busy_native_writer_lock_refuses_backup_without_source_changes(self):
        try:
            import fcntl
        except ImportError:
            self.skipTest("host has no flock")
        with (self.source / "history.events").open("rb") as owner:
            fcntl.flock(owner.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            with self.assertRaises(OSError):
                reader.backup(self.source, self.archive)
        self.assertFalse(self.archive.exists())
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_unavailable_atomic_publication_leaves_no_final_directory(self):
        reader.backup(self.source, self.archive)
        with mock.patch.object(reader, "publish_directory",
                               side_effect=OSError(errno.ENOTSUP, "fictional unsupported filesystem")):
            with self.assertRaises(OSError):
                reader.restore(self.archive, self.destination)
        self.assertFalse(self.destination.exists())
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_directory_sync_failure_after_publication_retains_verified_output(self):
        reader.backup(self.source, self.archive)
        real_sync = reader.sync_directory
        observed = False

        def fail_after_publication(path):
            nonlocal observed
            if Path(path) == self.root and self.destination.exists():
                observed = True
                raise OSError(errno.EIO, "fictional directory sync failure")
            return real_sync(path)

        with mock.patch.object(reader, "sync_directory", side_effect=fail_after_publication):
            with self.assertRaises(OSError):
                reader.restore(self.archive, self.destination)
        self.assertTrue(observed)
        self.assert_pair(self.destination)
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_archive_change_during_restore_prevents_publication(self):
        reader.backup(self.source, self.archive)
        original_archive = self.archive.read_bytes()
        real_transfer = reader.transfer
        copies = 0

        def copy_then_change_archive(src, dest=None):
            nonlocal copies
            result = real_transfer(src, dest)
            if dest is not None:
                copies += 1
                if copies == 2:
                    with self.archive.open("ab") as out:
                        out.write(b"fictional archive append")
            return result

        with mock.patch.object(reader, "transfer", side_effect=copy_then_change_archive):
            with self.assertRaises(reader.Invalid):
                reader.restore(self.archive, self.destination)
        self.assertEqual(copies, 2)
        self.assertFalse(self.destination.exists())
        self.assertEqual(self.archive.read_bytes(), original_archive + b"fictional archive append")
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_backup_directory_sync_failure_retains_complete_archive(self):
        real_sync = reader.sync_directory
        observed = False

        def fail_after_publication(path):
            nonlocal observed
            if Path(path) == self.root and self.archive.exists():
                observed = True
                raise OSError(errno.EIO, "fictional backup directory sync failure")
            return real_sync(path)

        with mock.patch.object(reader, "sync_directory", side_effect=fail_after_publication):
            with self.assertRaises(reader.PublicationUncertain):
                reader.backup(self.source, self.archive)
        self.assertTrue(observed)
        self.assertEqual(reader.verify(self.archive)["records"], 22)
        reader.restore(self.archive, self.destination)
        self.assert_pair(self.destination)
        self.assert_pair(self.source)
        self.assert_no_staging()

    def test_existing_destination_and_contents_remain_unchanged(self):
        reader.backup(self.source, self.archive)
        self.destination.mkdir()
        sentinel = self.destination / "keep.txt"
        sentinel.write_bytes(b"fictional existing destination")
        with self.assertRaises(FileExistsError):
            reader.restore(self.archive, self.destination)
        self.assertEqual(list(self.destination.iterdir()), [sentinel])
        self.assertEqual(sentinel.read_bytes(), b"fictional existing destination")
        self.assert_no_staging()

    def test_destination_created_just_before_publication_is_not_replaced(self):
        reader.backup(self.source, self.archive)
        real_publish = reader.publish_directory
        existing_identity = None

        def concurrent_destination(staging, target):
            nonlocal existing_identity
            self.destination.mkdir()
            existing_identity = self.destination.stat().st_ino
            return real_publish(staging, target)

        with mock.patch.object(reader, "publish_directory", side_effect=concurrent_destination):
            with self.assertRaises(FileExistsError):
                reader.restore(self.archive, self.destination)
        self.assertEqual(self.destination.stat().st_ino, existing_identity)
        self.assertEqual(list(self.destination.iterdir()), [])
        self.assert_pair(self.source)
        self.assert_no_staging()

    @unittest.skipUnless(hasattr(os, "O_NOFOLLOW"), "host lacks no-follow open")
    def test_symlink_source_and_destination_are_refused(self):
        reader.backup(self.source, self.archive)
        self.destination.symlink_to(self.source, target_is_directory=True)
        with self.assertRaises(FileExistsError):
            reader.restore(self.archive, self.destination)
        self.assertTrue(self.destination.is_symlink())
        self.assert_pair(self.source)
        self.destination.unlink()
        preserved = self.root / "fictional.events"
        (self.source / "history.events").rename(preserved)
        (self.source / "history.events").symlink_to(preserved)
        with self.assertRaises((OSError, reader.Invalid)):
            reader.backup(self.source, self.root / "another.zip")
        self.assertEqual(preserved.read_bytes(), self.original["history.events"])
        self.assertFalse((self.root / "another.zip").exists())
        self.assert_no_staging()

    @unittest.skipUnless(os.name == "posix", "POSIX modes only")
    def test_imported_api_uses_private_modes_under_permissive_umask(self):
        previous = os.umask(0)
        try:
            reader.backup(self.source, self.archive)
            reader.restore(self.archive, self.destination)
        finally:
            os.umask(previous)
        self.assertEqual(stat.S_IMODE(self.archive.stat().st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(self.destination.stat().st_mode), 0o700)
        for name in reader.FILES:
            self.assertEqual(stat.S_IMODE((self.destination / name).stat().st_mode), 0o600)
        self.assert_pair(self.destination)
        self.assert_no_staging()


if __name__ == "__main__":
    unittest.main()
