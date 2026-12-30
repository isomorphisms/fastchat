#!/usr/bin/env python3
"""Read-only FC02/FC03 snapshot reader and byte-exact local archive (stdlib)."""
import argparse
import base64
import ctypes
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


class PublicationUncertain(OSError):
    """Complete output exists, but the final directory sync failed."""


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


class ResponseUTF8:
    """Match the native writer's validation at scalar completion.

    A durable interrupted response may end with E0 80, ED A0 or F4 90.
    Native code checks scalar range only when its last continuation arrives.
    Keep at most three unfinished bytes; strictly decode complete scalars.
    """
    def __init__(self):
        self.pending = b""

    def feed(self, block):
        data = self.pending + block
        self.pending = b""
        if not data:
            return
        index = len(data)-1
        lower = max(0, len(data)-4)
        while index >= lower and data[index] & 0xc0 == 0x80:
            index -= 1
        if index >= lower:
            lead = data[index]
            width = (2 if 0xc2 <= lead <= 0xdf else
                     3 if 0xe0 <= lead <= 0xef else
                     4 if 0xf0 <= lead <= 0xf4 else 0)
            if width and len(data)-index < width:
                self.pending, data = data[index:], data[:index]
        utf8(data)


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
    """Check pinned replay and writer publication rules without recovery writes."""
    jsize, asize = size(journal), size(arena)
    journal.seek(0)
    pos = seq = request = attempt = phase = base = extent = high = 0
    pending = False
    response_crc = INIT
    decoder = ResponseUTF8()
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
            decoder = ResponseUTF8()
        else:
            require(q == request+(event == 1) and a == attempt,
                    "request/attempt identity")
            require(not n or event in (1,11), "unexpected payload")
        if event in (1,11):
            require(n != 0, "empty text payload")
            utf8(payload)
        old_end = base+extent
        require(old_end <= end <= asize, "response extent")
        # Both writers flush new bytes with PREFIX before publishing metadata.
        # Replay alone accepts checksummed growth even on START or COMPLETE.
        require((end > old_end) == (event == 3),
                "response extent must advance exactly on PREFIX at sequence %d" % s)
        arena.seek(old_end)
        remaining = end-old_end
        while remaining:
            block = exact(arena, min(remaining, CHUNK))
            response_crc = crc(block, response_crc)
            decoder.feed(block)
            remaining -= len(block)
        require(response_crc == rc, "response CRC at sequence %d" % s)
        require(event != 4 or not decoder.pending, "incomplete completed UTF-8")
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
            decoder = ResponseUTF8()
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
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode), "not a regular file")
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
                 | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    try:
        opened = os.fstat(fd)
        require(stat.S_ISREG(opened.st_mode)
                and (before.st_dev, before.st_ino) == (opened.st_dev, opened.st_ino),
                "input changed while opening")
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


def sync_directory(path):
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def output_path(path, source=None):
    """Reuse the private, outside-checkout staging policy of browser-transfer."""
    path = Path(path)
    require(path.name not in ("", ".", ".."), "invalid output name")
    parent = path.parent.resolve(strict=True)
    st = parent.stat()
    require(stat.S_ISDIR(st.st_mode) and st.st_mode & 0o077 == 0,
            "output parent must be private")
    if hasattr(os, "getuid"):
        require(st.st_uid == os.getuid(), "output parent belongs to another user")
    require(not any((p / ".git").exists() for p in (parent, *parent.parents)),
            "archive output must be outside a checkout")
    if source is not None:
        original = Path(source).resolve(strict=True)
        require(parent != original and original not in parent.parents,
                "archive output must be outside the source snapshot")
    target = parent / path.name
    if os.path.lexists(target):
        raise FileExistsError("output already exists")
    # Check directory fsync support before creating any output.
    sync_directory(parent)
    return target


def create_private(path):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL
                 | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_BINARY", 0), 0o600)
    try:
        os.fchmod(fd, 0o600)
        return os.fdopen(fd, "wb")
    except BaseException:
        os.close(fd)
        raise


def publish_directory(staging, target):
    """Atomic, no-replace directory publication; no check-then-rename fallback.

    The read-only decoder remains portable. Durable restore currently requires
    Linux renameat2 and a filesystem implementing RENAME_NOREPLACE.
    """
    require(sys.platform.startswith("linux"), "atomic restore unavailable")
    libc = ctypes.CDLL(None, use_errno=True)
    rename = getattr(libc, "renameat2", None)
    require(rename is not None, "atomic restore unavailable")
    rename.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int,
                      ctypes.c_char_p, ctypes.c_uint)
    rename.restype = ctypes.c_int
    # AT_FDCWD and RENAME_NOREPLACE, from the Linux UAPI.
    if rename(-100, os.fsencode(staging), -100, os.fsencode(target), 1) != 0:
        raise OSError(ctypes.get_errno(), "restore publication failed")


def publication_barrier(parent):
    try:
        sync_directory(parent)
    except OSError as exc:
        # Complete verified data already exists. Never remove it on this path.
        raise PublicationUncertain("complete output exists; directory sync failed") from exc


def backup(directory, target):
    """Publish only after validation, copy, source stability and readback."""
    target = output_path(target, source=directory)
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
        archive_report = verify(tmp)
        require({k: v for k, v in archive_report.items() if k != "archive_sha256"}
                == report, "archive readback mismatch")
        with open(tmp, "rb") as f:
            os.fsync(f.fileno())
        # No overwrite, including symlinks. Requires local hard-link support.
        os.link(tmp,target)
        os.unlink(tmp)
        tmp = None
        publication_barrier(target.parent)
        return archive_report
    finally:
        if tmp is not None:
            os.unlink(tmp)


def sha256_text(value):
    return (isinstance(value, str) and len(value) == 64
            and all(c in "0123456789abcdef" for c in value))


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "duplicate manifest key")
        result[key] = value
    return result


@contextmanager
def checked_archive(path, archive_sha256=None):
    if archive_sha256 is not None:
        require(sha256_text(archive_sha256), "invalid external archive digest")
    # Hold one descriptor from hashing through extraction. A path replacement
    # cannot switch the archive after its trusted receipt has been checked.
    with open_regular(path) as archive:
        before = file_signature(archive)
        actual_sha256 = transfer(archive)["sha256"]
        require(archive_sha256 is None or actual_sha256 == archive_sha256,
                "external archive digest mismatch")
        with zipfile.ZipFile(archive,"r") as z:
            names = z.namelist()
            require(len(names) == 3 and set(names) == set(FILES+("manifest.json",)),
                    "unexpected or duplicate archive members")
            require(all(x.compress_type == zipfile.ZIP_STORED and not x.flag_bits & 1
                        for x in z.infolist()), "unsupported archive encoding")
            require(z.getinfo("manifest.json").file_size <= 4096, "manifest too large")
            manifest = json.loads(z.read("manifest.json"), object_pairs_hook=unique_object)
            require(isinstance(manifest,dict) and set(manifest) == {"format","files"}
                    and manifest["format"] == FORMAT and isinstance(manifest["files"],dict)
                    and set(manifest["files"]) == set(FILES), "manifest schema")
            for name in FILES:
                entry = manifest["files"][name]
                require(isinstance(entry, dict) and set(entry) == {"bytes", "sha256"}
                        and type(entry["bytes"]) is int and entry["bytes"] >= 0
                        and entry["bytes"] == z.getinfo(name).file_size
                        and sha256_text(entry["sha256"]), "manifest file schema")
                with z.open(name) as member:
                    require(transfer(member) == entry, "archive member digest")
            with z.open(FILES[0]) as j, z.open(FILES[1]) as a:
                report = scan(j,a)
            report["archive_sha256"] = actual_sha256
            yield z, manifest, report
        require(file_signature(archive) == before
                and transfer(archive)["sha256"] == actual_sha256,
                "archive changed during verification or restore")


def verify(path, archive_sha256=None):
    with checked_archive(path, archive_sha256) as (_,__,report):
        return report


def restore(path, directory, archive_sha256=None):
    """Publish a complete verified pair; never overwrite an existing name."""
    target = output_path(directory)
    staging = None
    try:
        with checked_archive(path, archive_sha256) as (z,manifest,report):
            staging = Path(tempfile.mkdtemp(prefix=".fc-restore-", dir=target.parent))
            for name in FILES:
                with z.open(name) as src, create_private(staging/name) as out:
                    require(transfer(src,out) == manifest["files"][name], "restore digest")
                    out.flush()
                    os.fsync(out.fileno())
            with snapshot(staging) as (j,a):
                require(scan(j,a) == {k: v for k, v in report.items()
                                     if k != "archive_sha256"}, "restore readback")
                require([transfer(x) for x in (j,a)] ==
                        [manifest["files"][x] for x in FILES], "restore byte readback")
            sync_directory(staging)
        # checked_archive has now repeated its source hash/stability check.
        publish_directory(staging, target)
        staging = None
        publication_barrier(target.parent)
        return report
    finally:
        if staging is not None:
            shutil.rmtree(staging)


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
    v.add_argument("--archive-sha256", help="trusted external SHA-256 of the whole ZIP")
    r = sub.add_parser("restore")
    r.add_argument("archive")
    r.add_argument("new_directory")
    r.add_argument("--archive-sha256", help="trusted external SHA-256 of the whole ZIP")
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
            report = verify(args.archive,args.archive_sha256)
        else:
            report = restore(args.archive,args.new_directory,args.archive_sha256)
        print(json.dumps(report,sort_keys=True))
    except (OSError, ValueError, zipfile.BadZipFile, RuntimeError, struct.error) as exc:
        # Do not dump conversation content or paths to shared logs.
        if isinstance(exc, PublicationUncertain):
            p.exit(1,"complete output exists; publication durability is uncertain; verify it before retrying\n")
        p.exit(1,"archive operation failed: "+type(exc).__name__+"\n")


if __name__ == "__main__":
    main()
