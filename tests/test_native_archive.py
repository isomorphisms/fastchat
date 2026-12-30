"""Run real pinned native cores on disposable fictional stores, never user data.

Arguments: CURRENT_BINARY LEGACY_BINARY RECEIPT_DIRECTORY. The two binaries are
built through ICK from different conversation.c revisions by the Grease recipe.
"""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import fc_journal_archive as reader
from test_fc_journal_archive import fixture, changed, le, publication_cases


def digest(path):
    with open(path, "rb") as source:
        checksum = hashlib.sha256()
        for block in iter(lambda: source.read(65536), b""):
            checksum.update(block)
    return checksum.hexdigest()


class NativeArchiveTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def run_native(self, binary, mode, store, code=0):
        completed = subprocess.run([str(binary), mode, str(store)],
                                   capture_output=True, timeout=15, check=False)
        self.assertEqual(completed.returncode, code,
                         (mode, completed.stdout, completed.stderr))
        return completed.stdout

    def make(self, mode="mixed", binary=None, code=0):
        store = self.root / (mode + "-store")
        self.run_native(binary or CURRENT, mode, store, code)
        return store

    def scan(self, store, **kwargs):
        with reader.snapshot(store) as (journal, arena):
            return reader.scan(journal, arena, **kwargs)

    def pair(self, store):
        return tuple(digest(store / name) for name in reader.FILES)

    def clone_dump(self, store, name, binary=None, code=0):
        clone = self.root / name
        shutil.copytree(store, clone)
        return self.run_native(binary or CURRENT, "dump", clone, code)

    def roundtrip(self, store):
        before = self.pair(store)
        archive = self.root / "fictional.zip"
        report = reader.backup(store, archive)
        restored = self.root / "restored"
        self.assertEqual(reader.restore(archive, restored), report)
        self.assertEqual(self.pair(store), before)
        self.assertEqual(self.pair(restored), before)
        self.assertEqual(self.clone_dump(store, "native-original"),
                         self.clone_dump(restored, "native-restored"))
        self.assertEqual(self.pair(store), before)
        self.assertEqual(self.pair(restored), before)
        return report

    def test_actual_writer_matches_independent_binary_fixture(self):
        store = self.make()
        expected, _, _, _ = fixture()
        self.assertEqual((store / "history.events").read_bytes(), b"".join(expected))
        report = self.scan(store)
        self.assertEqual(report["versions"], {"FC02": 21, "FC03": 1})
        self.assertEqual(report["referenced_arena_bytes"], 33)
        self.assertEqual(report["phase"], "failed")
        arena = (store / "responses.arena").read_bytes()
        self.assertEqual(arena[:33], "é!".encode() + b"partialretry answerlast answer")
        self.assertEqual(arena[33:], bytes(65536 - 33))
        for number, text in enumerate(("é!".encode(), b"partial", b"retry answer", b"last answer"), 1):
            start, end = self.scan(store, wanted_attempt=number)["selected_attempt_range"]
            self.assertEqual(arena[start:end], text)
        self.roundtrip(store)

    def test_actual_legacy_writer_and_both_readers(self):
        store = self.make("legacy", LEGACY)
        report = self.scan(store)
        self.assertEqual(report["versions"], {"FC02": 6, "FC03": 0})
        self.assertEqual(self.clone_dump(store, "legacy-reader", LEGACY),
                         self.clone_dump(store, "current-reader"))
        self.roundtrip(store)

    def test_publication_against_pinned_native_replay(self):
        # Both pinned native readers accept monotone, checksum-correct extents
        # even when neither pinned writer could have published those bytes.
        for name, attempt, records, arena, valid in publication_cases():
            with self.subTest(case=name, attempt=attempt):
                tag = name + str(attempt)
                store = self.root / tag
                store.mkdir()
                (store / "history.events").write_bytes(b"".join(records))
                (store / "responses.arena").write_bytes(arena)
                before = self.pair(store)
                dump = self.clone_dump(store, "current-" + tag)
                if attempt == 1:  # Pre-FC03 binary only understands FC02.
                    self.assertEqual(dump, self.clone_dump(store, "legacy-" + tag, LEGACY))
                response = dump.splitlines()[-1]
                self.assertEqual(response, b"response\t" + (b"" if name == "empty" else b"78"))
                if valid:
                    bounds = self.scan(store, wanted_attempt=attempt)["selected_attempt_range"]
                    self.assertEqual(arena[slice(*bounds)].hex().encode(), response.split(b"\t")[1])
                else:
                    with self.assertRaisesRegex(reader.Invalid, "PREFIX"):
                        self.scan(store)
                self.assertEqual(self.pair(store), before)

    def test_actual_old_reader_rejects_fc03_and_accepts_projection(self):
        store = self.make()
        before = self.pair(store)
        self.clone_dump(store, "legacy-rejection", LEGACY, 3)
        projected = self.root / "projected"
        shutil.copytree(store, projected)
        source = (store / "history.events").read_bytes()
        records = []
        sidecar = {}
        position = 0
        while position < len(source):
            length = int.from_bytes(source[position+4:position+8], "little")
            raw = source[position:position+length]
            record, original = reader.fc02_record_projection(raw)
            records.append(record)
            if original is not None:
                sidecar[len(records)] = original
            position += length
        (projected / "history.events").write_bytes(b"".join(records))
        self.assertEqual(self.clone_dump(projected, "legacy-projection", LEGACY),
                         self.clone_dump(store, "current-original"))
        restored = b"".join(sidecar.get(i, raw) for i, raw in enumerate(records, 1))
        self.assertEqual(restored, source)
        self.assertEqual(hashlib.sha256(restored).hexdigest(), before[0])
        self.assertEqual(self.pair(store), before)

    def test_actual_crash_after_fc03_before_attempt(self):
        store = self.make("pending", code=73)
        events = []
        report = self.scan(store, emit=events.append)
        self.assertEqual(report["versions"], {"FC02": 0, "FC03": 1})
        self.assertEqual(report["attempt"], 0)
        self.assertEqual(report["phase"], "submitted")
        self.assertEqual(events[0]["original_route"]["model"], "fictional-model")
        self.clone_dump(store, "old-pending", LEGACY, 3)
        self.roundtrip(store)
        # Real recovery wrote a transport-loss record to its disposable clone.
        self.assertEqual(self.scan(self.root / "native-restored")["phase"], "uncertain")
        self.assertEqual(self.scan(store)["records"], 1)
        raw = (store / "history.events").read_bytes()
        projected, sidecar = reader.fc02_record_projection(raw)
        self.assertEqual(sidecar, raw)
        clone = self.root / "pending-projection"
        shutil.copytree(store, clone)
        (clone / "history.events").write_bytes(projected)
        legacy_output = self.run_native(LEGACY, "dump", clone)
        # With no ATTEMPT_SUBMIT there is no legacy route to recover. Do not
        # infer it from the current app settings or call this a safe retry.
        self.assertIn(b"turn\t1\t0\t4\t70656e64696e67\t0\t\t\t\n", legacy_output)
        self.assertNotIn(b"prepared\t", legacy_output)

    def test_actual_cancellation(self):
        store = self.make("cancelled")
        self.assertEqual(self.scan(store)["phase"], "cancelled")
        self.roundtrip(store)

    def test_interrupted_incomplete_scalars_match_native(self):
        for suffix, prefix in (("e080", b"\xe0\x80"), ("eda0", b"\xed\xa0"),
                               ("f490", b"\xf4\x90")):
            with self.subTest(prefix=suffix):
                store = self.make("prefix-" + suffix)
                report = self.scan(store)
                self.assertEqual(report["phase"], "uncertain")
                self.assertEqual(report["referenced_arena_bytes"], 2)
                self.assertEqual((store / "responses.arena").read_bytes()[:2], prefix)
                self.assertEqual(self.clone_dump(store, "prefix-current-" + suffix),
                                 self.clone_dump(store, "prefix-legacy-" + suffix, LEGACY))

    def test_torn_suffix_is_preserved_but_native_recovers_only_copy(self):
        store = self.make()
        original = (store / "history.events").read_bytes()
        records, _, _, _ = fixture()
        suffix = records[6][:70]
        (store / "history.events").write_bytes(original + suffix)
        report = self.roundtrip(store)
        self.assertEqual(report["torn_tail_bytes"], 70)
        self.assertEqual((self.root / "native-restored" / "history.events").read_bytes(), original)
        self.assertEqual((store / "history.events").read_bytes(), original + suffix)

    def test_semantic_mutations_rejected_by_native_and_portable(self):
        records, arena, _, _ = fixture()
        mutations = (
            (6, changed(records[6], 60, bytes(4), False)),
            (6, changed(records[6], 8, le(99, 8))),
            (6, changed(records[6], 64, b"X")),
            (7, changed(records[7], len(records[7])-1, b"x")),
            (9, changed(records[9], 32, le(len(arena)+1, 8))),
            (9, changed(records[9], 40, le(0, 4))),
            (3, changed(records[3], 44, le(4, 4))),
        )
        for number, (index, record) in enumerate(mutations):
            with self.subTest(mutation=number):
                altered = records.copy()
                altered[index] = record
                store = self.root / ("mutation-" + str(number))
                store.mkdir()
                (store / "history.events").write_bytes(b"".join(altered))
                (store / "responses.arena").write_bytes(arena)
                before = self.pair(store)
                with self.assertRaises(reader.Invalid):
                    self.scan(store)
                self.clone_dump(store, "mutant-native-" + str(number), code=3)
                self.assertEqual(self.pair(store), before)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit("usage: test_native_archive.py CURRENT LEGACY RECEIPT_DIRECTORY")
    CURRENT, LEGACY, RECEIPTS = (Path(arg).resolve() for arg in sys.argv[1:])
    if not CURRENT.is_file() or not LEGACY.is_file():
        raise SystemExit("Both real ICK-built native executables are required")
    RECEIPTS.mkdir(parents=True, exist_ok=True)
    sys.argv[1:] = ["-v"]
    result = unittest.main(exit=False).result
    fields = [("current_binary_sha256", digest(CURRENT)),
              ("legacy_binary_sha256", digest(LEGACY)),
              ("executed_tests", str(result.testsRun)),
              ("result", "PASS" if result.wasSuccessful() else "FAIL")]
    (RECEIPTS / "native-archive.tsv").write_text(
        "".join(key + "\t" + value + "\n" for key, value in fields))
    raise SystemExit(0 if result.wasSuccessful() else 1)
