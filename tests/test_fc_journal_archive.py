"""Fictional journals encoded independently of the archive reader."""
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
import warnings
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import fc_journal_archive as reader


def oracle_crc(data):
    c = 0xffffffff
    for byte in data:
        c ^= byte
        for _ in range(8):
            c = (c >> 1) ^ (0xedb88320 if c & 1 else 0)
    return c


def le(value, width):
    return value.to_bytes(width, "little")


def provider(backend=2, model=b"fictional-model"):
    fields = (b"https://fictional.invalid", b"/chat", model)
    return bytes([1,backend]) + b"".join(le(len(x),2) for x in fields) + b"".join(fields)


def encode(seq, request, attempt, extent, response, event, payload=b"", extra=b"", magic=b"FC02"):
    data = (magic + le(64+len(payload)+len(extra),4)
            + b"".join(le(x,8) for x in (seq,request,attempt,extent))
            + le(oracle_crc(response),4) + le(event,4) + le(len(payload),4)
            + le(1,8) + bytes(4) + payload + extra)
    return data[:60]+le(oracle_crc(data),4)+data[64:]


def fixture():
    records = []
    def event(q,a,end,response,e,p=b"",extra=b"",magic=b"FC02"):
        records.append(encode(len(records)+1,q,a,end,response,e,p,extra,magic))
    a1 = "é!".encode()
    a2 = b"partial"
    a3 = b"retry answer"
    a4 = b"last answer"
    end1 = len(a1)
    end2 = end1+len(a2)
    end3 = end2+len(a3)
    end4 = end3+len(a4)
    event(1,0,0,b"",1,b"first")
    event(1,1,0,b"",10)  # historical unrecorded route
    event(1,1,0,b"",2)
    event(1,1,1,a1[:1],3)  # UTF-8 character split across records
    event(1,1,end1,a1,3)
    event(1,1,end1,a1,4)
    prompt = "new λ".encode()
    frozen = prompt+b"\nfictional context"
    route = provider()
    event(2,1,end1,a1,1,prompt,le(len(frozen),4)+frozen+route,b"FC03")
    event(2,2,end1,b"",10,route)
    event(2,2,end1,b"",2)
    event(2,2,end2,a2,3)
    event(2,2,end2,a2,11,b"fictional tool")
    event(2,2,end2,a2,8)
    event(2,2,end2,a2,9)
    event(2,3,end2,b"",10,route)
    event(2,3,end2,b"",2)
    event(2,3,end3,a3,3)
    event(2,3,end3,a3,4)
    event(3,3,end3,a3,1,b"last")
    event(3,4,end3,b"",10,provider(3))
    event(3,4,end3,b"",2)
    event(3,4,end4,a4,3)
    event(3,4,end4,a4,7)
    return records,a1+a2+a3+a4+b"\0"*64+b"unreferenced fictional bytes",prompt,frozen


def scan(records,arena,**kw):
    return reader.scan(io.BytesIO(b"".join(records)),io.BytesIO(arena),**kw)


def publication_cases():
    # Vary which event first references x. Rebuild both CRCs independently.
    # FC03 follows a completed FC02 turn, so the new attempt has a nonzero base.
    records, arena, _, _ = fixture()
    for attempt, count, base in ((1, 2, 0), (2, 8, 3)):
        for name, events, valid in (
                ("start",    [(2,1), (4,1)], False),
                ("complete", [(2,0), (4,1)], False),
                ("prefix",   [(2,0), (3,1), (4,1)], True),
                ("empty",    [(2,0), (4,0)], True)):
            history = records[:count]
            for event, size in events:
                history.append(encode(len(history)+1, attempt, attempt, base+size,
                                      b"x"[:size], event))
            yield name, attempt, history, arena[:base]+b"x", valid


def changed(raw, offset, data, repair=True):
    out = bytearray(raw)
    out[offset:offset+len(data)] = data
    if repair:
        out[60:64] = bytes(4)
        out[60:64] = le(oracle_crc(out),4)
    return bytes(out)


class ArchiveTests(unittest.TestCase):
    def test_only_prefix_publishes_response_bytes(self):
        for name, attempt, records, arena, valid in publication_cases():
            with self.subTest(case=name, attempt=attempt):
                if valid:
                    result = scan(records, arena, wanted_attempt=attempt)
                    self.assertEqual(result["phase"], "completed")
                    start, end = result["selected_attempt_range"]
                    self.assertEqual(arena[start:end], b"" if name == "empty" else b"x")
                    continue
                with self.assertRaisesRegex(reader.Invalid, "PREFIX"):
                    scan(records, arena)
                with tempfile.TemporaryDirectory() as tmp:
                    source = Path(tmp)/"original"
                    source.mkdir()
                    journal = b"".join(records)
                    (source/"history.events").write_bytes(journal)
                    (source/"responses.arena").write_bytes(arena)
                    target = Path(tmp)/"refused.zip"
                    with self.assertRaisesRegex(reader.Invalid, "PREFIX"):
                        reader.backup(source, target)
                    self.assertFalse(target.exists())
                    self.assertEqual((source/"history.events").read_bytes(), journal)
                    self.assertEqual((source/"responses.arena").read_bytes(), arena)

    def test_prefix_must_advance_and_completion_cannot_extend_it(self):
        records, arena, _, _ = fixture()
        # First attempt ends with two PREFIX records for a split UTF-8 scalar.
        # The second attempt reaches a TOOL event after publishing "partial".
        self.assertEqual(scan(records[:6], arena)["phase"], "completed")
        for event in (3, 4, 5, 7, 8, 11):
            with self.subTest(event=event):
                reply = b"partial" if event == 3 else b"partialx"
                extra = encode(11, 2, 2, 3+len(reply), reply, event,
                               b"tool" if event == 11 else b"")
                with self.assertRaisesRegex(reader.Invalid, "PREFIX"):
                    scan(records[:10]+[extra], arena[:10]+b"x")

    def test_incomplete_native_scalar_prefixes_and_completed_invalid_scalars(self):
        for prefix in (b"\xe0\x80", b"\xed\xa0", b"\xf4\x90"):
            with self.subTest(prefix=prefix):
                records = [encode(1,1,0,0,b"",1,b"fictional"),
                           encode(2,1,1,0,b"",10),
                           encode(3,1,1,0,b"",2),
                           encode(4,1,1,len(prefix),prefix,3),
                           encode(5,1,1,len(prefix),prefix,8)]
                self.assertEqual(scan(records,prefix)["phase"], "uncertain")
                complete = records[:-1] + [encode(5,1,1,len(prefix),prefix,4)]
                with self.assertRaises(reader.Invalid):
                    scan(complete,prefix)
                # A final continuation reveals the invalid scalar. Correct
                # journal/response checksums must not hide the semantic error.
                suffix = b"\x80" * (2 if prefix[0] == 0xf4 else 1)
                response = prefix + suffix
                invalid = records[:3] + [encode(4,1,1,len(response),response,3)]
                with self.assertRaises(reader.Invalid):
                    scan(invalid,response)

    def test_external_digest_rejects_internally_rehashed_changed_archive(self):
        records,arena,_,_=fixture()
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            source=root/"source"
            source.mkdir()
            (source/"history.events").write_bytes(b"".join(records))
            (source/"responses.arena").write_bytes(arena)
            original=root/"original.zip"
            report=reader.backup(source,original)
            checksum=hashlib.sha256(original.read_bytes()).hexdigest()
            self.assertEqual(report["archive_sha256"],checksum)
            self.assertEqual(reader.verify(original,checksum),report)
            with zipfile.ZipFile(original) as z:
                files={name:z.read(name) for name in z.namelist()}
            files["responses.arena"]=arena[:-1]+b"X"
            manifest=json.loads(files["manifest.json"])
            manifest["files"]["responses.arena"]["sha256"]=hashlib.sha256(files["responses.arena"]).hexdigest()
            files["manifest.json"]=json.dumps(manifest).encode()
            changed_zip=root/"changed.zip"
            with zipfile.ZipFile(changed_zip,"w") as z:
                for name,data in files.items():
                    z.writestr(name,data)
            reader.verify(changed_zip)  # Valid but different snapshot.
            with self.assertRaises(reader.Invalid):
                reader.verify(changed_zip,checksum)
            with self.assertRaises(reader.Invalid):
                reader.restore(changed_zip,root/"refused",checksum)
            self.assertFalse((root/"refused").exists())

    def test_private_staging_and_strict_manifest(self):
        records,arena,_,_=fixture()
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            source=root/"source"
            source.mkdir(mode=0o700)
            (source/"history.events").write_bytes(b"".join(records))
            (source/"responses.arena").write_bytes(arena)
            with self.assertRaises(reader.Invalid):
                reader.backup(source,source/"nested.zip")
            shared=root/"shared"
            shared.mkdir()
            os.chmod(shared,0o755)
            with self.assertRaises(reader.Invalid):
                reader.backup(source,shared/"refused.zip")
            checkout=root/"checkout"
            checkout.mkdir(mode=0o700)
            (checkout/".git").write_text("fictional checkout marker")
            with self.assertRaises(reader.Invalid):
                reader.backup(source,checkout/"refused.zip")
            archive=root/"good.zip"
            reader.backup(source,archive)
            with zipfile.ZipFile(archive) as z:
                files={name:z.read(name) for name in z.namelist()}
            duplicate=files["manifest.json"].replace(b'"format":', b'"format":"discarded", "format":',1)
            manifest=json.loads(files["manifest.json"])
            manifest["files"]["history.events"]["bytes"] = str(len(files["history.events"]))
            for number,data in enumerate((duplicate,json.dumps(manifest).encode())):
                bad=root/(str(number)+".zip")
                with zipfile.ZipFile(bad,"w") as z:
                    for name,value in files.items():
                        z.writestr(name,data if name=="manifest.json" else value)
                with self.assertRaises(reader.Invalid):
                    reader.restore(bad,root/("restore-"+str(number)))
                self.assertFalse((root/("restore-"+str(number))).exists())

    def test_independent_decode_and_attempt_ranges(self):
        records,arena,prompt,frozen = fixture()
        events=[]
        report=scan(records,arena,emit=events.append)
        self.assertEqual(report["versions"],{"FC02":21,"FC03":1})
        self.assertEqual(report["phase"],"failed")
        self.assertEqual(report["records"],22)
        self.assertEqual(events[0]["route"] if "route" in events[0] else None,None)
        self.assertIsNone(events[1]["route"])
        import base64
        self.assertEqual(base64.b64decode(events[6]["payload_b64"]),prompt)
        self.assertEqual(base64.b64decode(events[6]["prepared_b64"]),frozen)
        self.assertEqual(events[6]["original_route"]["model"],"fictional-model")
        self.assertEqual(events[7]["route"],events[13]["route"])
        self.assertEqual(events[10]["event"],"tool")
        for number,expected in enumerate(("é!".encode(),b"partial",b"retry answer",b"last answer"),1):
            a,b=scan(records,arena,wanted_attempt=number)["selected_attempt_range"]
            self.assertEqual(arena[a:b],expected)
        self.assertEqual(reader.crc(b"123456789"),0x340bc6d9)

    def test_backup_restore_torn_tail_and_no_credentials(self):
        records,arena,_,_=fixture()
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp)
            original=root/"original"
            original.mkdir()
            journal=b"".join(records)+b"FC03fictional torn fragment"
            (original/"history.events").write_bytes(journal)
            (original/"responses.arena").write_bytes(arena)
            (original/"settings").write_text("fictional credential sentinel")
            path=root/"archive.zip"
            report=reader.backup(original,path)
            self.assertEqual(report["torn_tail_bytes"],len(b"FC03fictional torn fragment"))
            self.assertEqual(reader.verify(path),report)
            with zipfile.ZipFile(path) as z:
                self.assertEqual(set(z.namelist()),{"history.events","responses.arena","manifest.json"})
                manifest=json.loads(z.read("manifest.json"))
                self.assertEqual(manifest["files"]["history.events"]["sha256"],hashlib.sha256(journal).hexdigest())
            restored=root/"restored"
            self.assertEqual(reader.restore(path,restored),report)
            self.assertEqual((restored/"history.events").read_bytes(),journal)
            self.assertEqual((restored/"responses.arena").read_bytes(),arena)
            self.assertEqual((original/"history.events").read_bytes(),journal)
            self.assertEqual((original/"responses.arena").read_bytes(),arena)
            with self.assertRaises(FileExistsError):
                reader.backup(original,path)
            with self.assertRaises(FileExistsError):
                reader.restore(path,restored)
            with zipfile.ZipFile(path,"a") as z:
                z.writestr("../unexpected","fictional")
            with self.assertRaises(reader.Invalid):
                reader.verify(path)

    def test_mutations(self):
        records,arena,_,_=fixture()
        mutations=[
            (6,changed(records[6],60,b"\0"*4,False)),  # CRC
            (6,changed(records[6],8,le(99,8))),  # sequence
            (6,changed(records[6],44,le(3,4))),  # FC03 non-submit
            (6,changed(records[6],64,b"X")),  # frozen prefix mismatch
            (6,changed(records[6],64+len("new λ".encode()),le(8192,4))),
            (7,changed(records[7],len(records[7])-1,b"x")),  # different route
            (9,changed(records[9],32,le(len(arena)+1,8))),  # outside arena
            (9,changed(records[9],40,le(0,4))),  # response CRC
            (3,changed(records[3],44,le(4,4))),  # completes split UTF8
            (2,changed(records[2],0,b"FC99")),
        ]
        for index,raw in mutations:
            with self.subTest(index=index,raw=raw[:64]):
                bad=records.copy()
                bad[index]=raw
                with self.assertRaises(reader.Invalid):
                    scan(bad,arena)
        with self.assertRaises(reader.Invalid):
            scan(records,b"x"+arena[1:])
        report=scan(records[:-1]+[records[-1][:63]],arena)
        self.assertEqual(report["torn_tail_bytes"],63)
        # Header + declared payload partially present.
        report=scan(records[:6]+[records[6][:70]],arena)
        self.assertEqual(report["torn_tail_bytes"],70)

    def test_projection_and_exact_sidecar_reassembly(self):
        records,arena,prompt,frozen=fixture()
        scan(records,arena)
        projected=[]
        sidecar={}
        for seq,raw in enumerate(records,1):
            p,side=reader.fc02_record_projection(raw)
            projected.append(p)
            if side is not None:
                sidecar[seq]=side
            # Independent pre-FC03 structural acceptance predicate.
            self.assertEqual(p[:4],b"FC02")
            self.assertEqual(len(p),64+int.from_bytes(p[48:52],"little"))
            self.assertEqual(int.from_bytes(p[4:8],"little"),len(p))
            self.assertEqual(int.from_bytes(p[60:64],"little"),
                             oracle_crc(p[:60]+bytes(4)+p[64:]))
        self.assertEqual(list(sidecar),[7])
        self.assertEqual(projected[6][64:],prompt)
        self.assertNotIn(frozen,projected[6])
        self.assertEqual(projected[6][8:60],records[6][8:60])
        self.assertEqual(scan(projected,arena)["phase"],"failed")
        self.assertEqual([sidecar.get(i,p) for i,p in enumerate(projected,1)],records)

    def test_archive_digest_mismatch(self):
        records,arena,_,_=fixture()
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/"bad.zip"
            journal=b"".join(records)
            manifest={"format":reader.FORMAT,"files":{
                "history.events":{"bytes":len(journal),"sha256":hashlib.sha256(journal).hexdigest()},
                "responses.arena":{"bytes":len(arena),"sha256":hashlib.sha256(arena).hexdigest()}}}
            with zipfile.ZipFile(path,"w") as z:
                z.writestr("history.events",journal)
                z.writestr("responses.arena",arena[:-1]+b"X")
                z.writestr("manifest.json",json.dumps(manifest))
            with self.assertRaises(reader.Invalid):
                reader.restore(path,Path(tmp)/"new")
            self.assertFalse((Path(tmp)/"new").exists())


if __name__ == "__main__":
    unittest.main()
