#!/usr/bin/env python3
"""Read-only FC02/FC03 snapshot reader and byte-exact local archive (stdlib)."""
import argparse
import base64
import codecs
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import sys
import tempfile
import zipfile
import zlib
from contextlib import contextmanager

FILES = ("history.events", "responses.arena")
FORMAT = "fastchat-journal-archive/1"
HEADER = struct.Struct("<4sIQQQQIIIQI")
MAX_RECORD = 64 + 2*1024 + 4 + 8191
CHUNK = 65536
INIT = 0xffffffff
MASKS = (0, 420, 2552, 2524, 0, 0, 0, 0)
EVENTS = ("invalid", "submit", "start", "prefix", "complete",
          "cancel_request", "cancel_ack", "failure", "transport_loss",
          "retry", "attempt_submit", "tool")
PHASES = ("idle", "submitted", "generating", "cancel_pending",
          "uncertain", "completed", "cancelled", "failed")


class Invalid(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise Invalid(message)


def crc(data, previous=INIT):
    # FastChat stores the reflected CRC state, NOT its final complement.
    return zlib.crc32(data, previous ^ INIT) ^ INIT


def record_crc(raw):
    return crc(raw[:60] + b"\0"*4 + raw[64:])


def b64(raw):
    return base64.b64encode(raw).decode("ascii")


def utf8(raw):
    try:
        return raw.decode("utf-8")
    except UnicodeError as exc:
        raise Invalid("invalid UTF-8") from exc


def route(raw):
    if not raw:
        return None
    require(len(raw) >= 8 and raw[0] == 1, "routing payload version")
    backend, a, b, c = struct.unpack_from("<BHHH", raw, 1)
    require(a < 512 and b < 256 and c < 129 and len(raw) == 8+a+b+c,
            "routing payload lengths")
    data = raw[8:]
    require(all(x >= 32 and x != 127 for x in data), "routing control byte")
    origin, path, model = map(utf8, (data[:a], data[a:a+b], data[a+b:]))
    require((backend == 1 and not data) or
            (backend in (2, 3) and origin.startswith("https://")
             and len(origin) > 8 and not any(x in origin[8:] for x in "/@?# ")
             and path.startswith("/") and not any(x in path for x in "?# ")
             and bool(model)), "routing identity")
    return dict(backend=backend, origin=origin, path=path, model=model)


def size(f):
    return f.seek(0, os.SEEK_END)


def exact(f, n):
    data = f.read(n)
    require(len(data) == n, "short read")
    return data


def scan(journal, arena, emit=None, wanted_attempt=None):
    """Mirror the pinned replay checks without performing recovery writes."""
    jsize, asize = size(journal), size(arena)
    journal.seek(0)
    pos = seq = request = attempt = phase = base = extent = high = 0
    pending = False
    response_crc = INIT
    decoder = codecs.getincrementaldecoder("utf-8")()
    prepared_route = None
    selected = None
    versions = {"FC02": 0, "FC03": 0}
    while jsize-pos >= 64:
        header = exact(journal, 64)
        magic, length, s, q, a, end, rc, event, n, conv, jc = HEADER.unpack(header)
        require(magic in (b"FC02", b"FC03") and 64 <= length <= MAX_RECORD,
                "record magic or length at byte %d" % pos)
        if length > jsize-pos:
            break
        raw = header + exact(journal, length-64)
        require(record_crc(raw) == jc, "record CRC at byte %d" % pos)
        require(s == seq+1 and conv == 1 and 0 < event < len(EVENTS),
                "event identity at sequence %d" % s)
        admissible = (phase in (0,5,6,7) if event == 1 else
                      phase == 4 if event == 9 else
                      pending if event == 10 else
                      (not pending or event == 8) and bool(MASKS[phase] & (1<<event)))
        require(admissible, "inadmissible event at sequence %d" % s)
        require(n <= 1024 and length >= 64+n, "payload length")
        payload = raw[64:64+n]
        frozen = None
        if magic == b"FC03":
            require(event == 1 and length >= 68+n, "FC03 submission layout")
            m = struct.unpack_from("<I", raw, 64+n)[0]
            require(0 < m <= 8191 and m >= n and 68+n+m <= length,
                    "prepared payload length")
            frozen = raw[68+n:68+n+m]
            require(frozen.startswith(payload), "prepared original prefix")
            utf8(frozen)
            prepared_route = route(raw[68+n+m:])
            require(prepared_route is not None and prepared_route["backend"] in (2,3),
                    "FC03 original route")
        else:
            require(length == 64+n, "FC02 payload length")
            if event == 1:
                prepared_route = None
        provider = None
        if event == 10:
            provider = route(payload)
            require(a == attempt+1 and q == request and end == high and rc == INIT,
                    "attempt identity/extent")
            require(prepared_route is None or provider == prepared_route,
                    "prepared route mismatch")
            base = end
            extent = 0
            response_crc = INIT
            decoder = codecs.getincrementaldecoder("utf-8")()
        else:
            require(q == request+(event == 1) and a == attempt,
                    "request/attempt identity")
            require(not n or event in (1,11), "unexpected payload")
        if event in (1,11):
            require(n != 0, "empty text payload")
            utf8(payload)
        require(base+extent <= end <= asize, "response extent")
        old_end = base+extent
        arena.seek(old_end)
        remaining = end-old_end
        while remaining:
            block = exact(arena, min(remaining, CHUNK))
            response_crc = crc(block, response_crc)
            try:
                decoder.decode(block, final=False)
            except UnicodeError as exc:
                raise Invalid("invalid response UTF-8") from exc
            remaining -= len(block)
        require(response_crc == rc, "response CRC at sequence %d" % s)
        require(event != 4 or not decoder.getstate()[0], "incomplete completed UTF-8")
        extent = end-base
        high = max(high, end)
        if wanted_attempt is not None and a == wanted_attempt:
            if event == 10:
                selected = (base, end)
            elif selected is not None and event not in (1,9):
                selected = (selected[0], end)
        if emit is not None:
            item = dict(sequence=s, conversation=conv, request=q, attempt=a,
                        offset=pos, length=length, version=magic.decode("ascii"),
                        event=EVENTS[event], event_crc=jc, response_crc=rc,
                        response_base=base, response_end=end,
                        payload_b64=b64(payload))
            if event == 10:
                item["route"] = provider
            if frozen is not None:
                item.update(prepared_b64=b64(frozen), original_route=prepared_route)
            emit(item)
        if event in (1,9):
            pending = True
        if event in (1,10):
            phase = 1
        if event in (10,8):
            pending = False
        if event == 2 and phase != 3:
            phase = 2
        phase = {4:5,5:3,6:6,7:7,8:4}.get(event, phase)
        if event in (1,9):
            base, extent, response_crc = high, 0, INIT
            decoder = codecs.getincrementaldecoder("utf-8")()
        seq, request, attempt = s, q, a
        pos += length
        versions[magic.decode("ascii")] += 1
    return dict(records=seq, versions=versions, journal_bytes=jsize,
                validated_journal_bytes=pos, torn_tail_bytes=jsize-pos,
                arena_bytes=asize, referenced_arena_bytes=high,
                phase=PHASES[phase], request=request, attempt=attempt,
                selected_attempt_range=selected)


def file_signature(f):
    st = os.fstat(f.fileno())
    return (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)


@contextmanager
def snapshot(directory):
    # Only use a quiesced/staged two-file snapshot. Lock also excludes native
    # FastChat's cooperative writer on systems with flock.
    with open_regular(Path(directory)/FILES[0]) as j, open_regular(Path(directory)/FILES[1]) as a:
        try:
            import fcntl
        except ImportError:
            pass
        else:
            fcntl.flock(j.fileno(), fcntl.LOCK_SH | fcntl.LOCK_NB)
        before = tuple(map(file_signature, (j,a)))
        yield j, a
        require(before == tuple(map(file_signature, (j,a))), "snapshot changed")


def open_regular(path):
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
                 | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    try:
        require(stat.S_ISREG(os.fstat(fd).st_mode), "not a regular file")
        return os.fdopen(fd, "rb")
    except BaseException:
        os.close(fd)
        raise


def transfer(src, dest=None):
    src.seek(0)
    digest = hashlib.sha256()
    n = 0
    while True:
        block = src.read(CHUNK)
        if not block:
            break
        digest.update(block)
        n += len(block)
        if dest is not None:
            dest.write(block)
    return dict(bytes=n, sha256=digest.hexdigest())


def backup(directory, target):
    """Publish only after validation, copy, source stability and readback."""
    target = Path(target)
    fd, tmp = tempfile.mkstemp(prefix=".fc-archive-", dir=target.parent)
    os.close(fd)
    try:
        with snapshot(directory) as (j,a):
            report = scan(j,a)
            with zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_STORED,
                                 allowZip64=True) as z:
                manifest = {"format": FORMAT, "files": {}}
                for name, src in zip(FILES, (j,a)):
                    with z.open(name, "w", force_zip64=True) as out:
                        manifest["files"][name] = transfer(src,out)
                z.writestr("manifest.json", json.dumps(manifest, sort_keys=True))
            # Compare a second source read with the bytes in the archive.
            require([transfer(x) for x in (j,a)] ==
                    [manifest["files"][x] for x in FILES], "source changed during copy")
        require(verify(tmp) == report, "archive readback mismatch")
        with open(tmp, "rb") as f:
            os.fsync(f.fileno())
        # No overwrite, including symlinks. Requires local hard-link support.
        os.link(tmp,target)
        return report
    finally:
        os.unlink(tmp)


@contextmanager
def checked_archive(path):
    with zipfile.ZipFile(path,"r") as z:
        names = z.namelist()
        require(len(names) == 3 and set(names) == set(FILES+("manifest.json",)),
                "unexpected or duplicate archive members")
        require(all(x.compress_type == zipfile.ZIP_STORED and not x.flag_bits & 1
                    for x in z.infolist()), "unsupported archive encoding")
        require(z.getinfo("manifest.json").file_size <= 4096, "manifest too large")
        manifest = json.loads(z.read("manifest.json"))
        require(isinstance(manifest,dict) and set(manifest) == {"format","files"}
                and manifest["format"] == FORMAT and isinstance(manifest["files"],dict)
                and set(manifest["files"]) == set(FILES), "manifest schema")
        for name in FILES:
            with z.open(name) as member:
                require(transfer(member) == manifest["files"][name], "archive member digest")
        with z.open(FILES[0]) as j, z.open(FILES[1]) as a:
            report = scan(j,a)
        yield z, manifest, report


def verify(path):
    with checked_archive(path) as (_,__,report):
        return report


def restore(path, directory):
    """Never extract arbitrary member paths or overwrite an existing directory."""
    target = Path(directory)
    with checked_archive(path) as (z,manifest,report):
        target.mkdir(mode=0o700)
        created = []
        try:
            for name in FILES:
                with z.open(name) as src, open(target/name, "xb") as out:
                    created.append(target/name)
                    require(transfer(src,out) == manifest["files"][name], "restore digest")
                    out.flush()
                    os.fsync(out.fileno())
            with snapshot(target) as (j,a):
                require(scan(j,a) == report, "restore readback")
        except BaseException:
            for p in created:
                p.unlink()
            target.rmdir()
            raise
    return report


def fc02_record_projection(raw):
    """Offline research primitive, not an application migration command.
    Returns (projected record, exact FC03 record or None).
    Call only after validating the complete journal with scan().
    """
    magic, length, s, q, a, end, rc, event, n, conv, jc = HEADER.unpack_from(raw)
    require(length == len(raw) and record_crc(raw) == jc, "invalid projection input")
    if magic == b"FC02":
        return raw, None
    require(magic == b"FC03" and event == 1, "invalid projection version/event")
    projected = bytearray(raw[:64+n])
    projected[:4] = b"FC02"
    struct.pack_into("<I",projected,4,len(projected))
    struct.pack_into("<I",projected,60,record_crc(projected))
    return bytes(projected), raw


def main():
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command",required=True)
    i = sub.add_parser("inspect",help="read only a quiesced two-file snapshot")
    i.add_argument("directory")
    i.add_argument("--events",action="store_true",help="PRIVATE JSONL including text; do not log")
    b = sub.add_parser("backup")
    b.add_argument("directory")
    b.add_argument("archive")
    v = sub.add_parser("verify")
    v.add_argument("archive")
    r = sub.add_parser("restore")
    r.add_argument("archive")
    r.add_argument("new_directory")
    a = sub.add_parser("response",help="PRIVATE raw bytes of one durable attempt")
    a.add_argument("directory")
    a.add_argument("attempt",type=int)
    args = p.parse_args()
    try:
        if args.command in ("inspect","response"):
            with snapshot(args.directory) as (j,a):
                report = scan(j,a)
                if args.command == "inspect" and args.events:
                    # Validate first; no text on a failed initial scan.
                    scan(j,a,emit=lambda event: print(json.dumps(event)))
                elif args.command == "response":
                    require(args.attempt > 0,"invalid attempt number")
                    selected = scan(j,a,wanted_attempt=args.attempt)["selected_attempt_range"]
                    require(selected is not None,"attempt not found")
                    start,end = selected
                    a.seek(start)
                    while end > start:
                        block = exact(a,min(end-start,CHUNK))
                        sys.stdout.buffer.write(block)
                        start += len(block)
                    return
        elif args.command == "backup":
            report = backup(args.directory,args.archive)
        elif args.command == "verify":
            report = verify(args.archive)
        else:
            report = restore(args.archive,args.new_directory)
        print(json.dumps(report,sort_keys=True))
    except (OSError, ValueError, zipfile.BadZipFile, RuntimeError, struct.error) as exc:
        # Do not dump conversation content or paths to shared logs.
        p.exit(1,"archive operation failed: "+type(exc).__name__+"\n")


if __name__ == "__main__":
    main()
