"""Linux host replay. Pass the two original GitHub core ZIPs in either order.
Only known ZIP bytes are accepted. No network, compiler, device or user store.
Exit 1 means at least one regression was reproduced. Exit 2 means invalid setup.
"""
import argparse
import hashlib
from pathlib import Path
import resource
import struct
import subprocess
import tempfile
from zipfile import ZipFile
import zlib

# SHA-256 of the original ZIP maps to the consumer revision, archive prefix,
# and verified executable SHA-256. The build artifacts are not redistributed.
BUILDS = {
    "4b5a023aa9eb692e799d9844bb5c8761ebbe802e8a4d9a051bc6eb74a61b0f64": (
        "1b8d9836b695c2bc5404581f588e3ac1ce8fce7e", "",
        "cf7e447365337926b47f5540f0d64ecf68a7c5e640f229936d583ec40ac49e2b"),
    "4b59261f45448d1d85e0d40cb018490cd8103543eca0e54129b3df26e5a3b5a8": (
        "47fe8a6f9401d4b2c82996c5627d104602c0c038", "fastchat/fastchat/",
        "ef500c9b0ad77f491929284862193bb08a8291ce5d8196e48512ebc9d120487c"),
}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def counters():
    # On Linux these include children already waited for by this process.
    lines = Path("/proc/self/io").read_text().splitlines()
    return {key: int(value) for key, value in (line.split(": ") for line in lines)}


def measure(program, root):
    before = counters()
    result = subprocess.run([program, "benchmark", "streaming", "fresh"],
                            cwd=root, capture_output=True, timeout=90)
    after = counters()
    check(result.returncode == 0 and not result.stderr, "benchmark failed")
    lines = result.stdout.decode().splitlines()
    row = dict(zip(lines[0].split("\t"), lines[1].split("\t")))
    check(row["response_bytes"] == "8388608" and row["response_crc"] == "31e202a1",
          "unexpected benchmark corpus")
    extra = after["wchar"] - before["wchar"] - len(result.stdout) - (
        int(row["data_bytes"]) + int(row["journal_bytes"]))
    # The report is a single buffered stdout write on the tested glibc host.
    # Print the raw count too so the one-write assumption is explicit.
    syscalls = after["syscw"] - before["syscw"]
    print(f'  reported_writes={row["writes"]} raw_syscw={syscalls} '
          f'less_one_stdout={syscalls - 1} extra_wchar_bytes={extra}')
    for line in lines[2:]:
        print(" ", line.replace("\t", "="))
    return extra != 0 or syscalls - 1 != int(row["writes"])


def move_extent_to_start(data, refresh_crc):
    # Negative fixture. START can only be published before the first answer.
    # Move the next PREFIX's complete extent/response CRC pair onto START.
    pos = 0
    while pos + 128 <= len(data):
        length = struct.unpack_from("<I", data, pos + 4)[0]
        check(64 <= length <= 1088, "unexpected header")
        if struct.unpack_from("<I", data, pos + 44)[0] == 2:
            check(length == 64 and struct.unpack_from("<Q", data, pos + 32)[0] == 0,
                  "unexpected START")
            check(struct.unpack_from("<I", data, pos + 108)[0] == 3 and
                  struct.unpack_from("<Q", data, pos + 96)[0] == 16384,
                  "expected 16 KiB PREFIX after START")
            data[pos + 32:pos + 44] = data[pos + 96:pos + 108]
            if refresh_crc:
                data[pos + 60:pos + 64] = bytes(4)
                crc = 0xffffffff ^ zlib.crc32(data[pos:pos + 64])
                struct.pack_into("<I", data, pos + 60, crc)
            return
        pos += length
    raise ValueError("missing START")


def replay(program, root, journal, arena):
    check(len(arena) == 8388608 and journal[-64:-60] == b"FC02" and
          struct.unpack_from("<I", journal, len(journal)-60)[0] == 64 and
          struct.unpack_from("<II", journal, len(journal)-20) == (4, 0),
          "expected COMPLETE with a 64-byte header and empty payload")
    failed = False
    for case in ("intact", "crc_flip", "torn_63", "length_65",
                 "start_stale_crc", "start_valid_crc"):
        folder = root / case
        folder.mkdir()
        (folder / "responses.arena").write_bytes(arena)
        before = bytearray(journal)
        if case == "crc_flip":
            before[-1] ^= 1
        elif case == "torn_63":
            del before[-1]
        elif case == "length_65":
            before[-60] ^= 1
        elif case.startswith("start_"):
            move_extent_to_start(before, case == "start_valid_crc")
        target = folder / "history.events"
        target.write_bytes(before)
        result = subprocess.run([program, "replay", case], cwd=root,
                                capture_output=True, timeout=30)
        after = target.read_bytes()
        terminal = struct.unpack_from("<I", after, len(after)-20)[0]
        changed = after != before
        print(f"  {case}: exit={result.returncode} changed={changed} "
              f"journal_bytes={len(before)}->{len(after)} final_event={terminal}")
        check((folder / "responses.arena").read_bytes() == arena, "arena changed")
        if case == "intact":
            check(not changed and result.returncode == 0 and
                  b"bytes\t8388608" in result.stdout, "intact replay failed")
        elif case in ("crc_flip", "start_stale_crc"):
            check(not changed and result.returncode != 0, "CRC control failed")
        elif case == "torn_63":
            check(changed and terminal == 8 and result.returncode != 0,
                  "torn-tail control failed")
        elif case == "start_valid_crc":
            failed |= changed or result.returncode == 0
        else:
            # Contradiction detectable in the complete header before any repair.
            failed |= changed or result.returncode == 0
    return failed


def audit(path):
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    check(digest in BUILDS, "unexpected artifact ZIP")
    revision, prefix, executable_hash = BUILDS[digest]
    print("FastChat", revision)
    with tempfile.TemporaryDirectory(prefix="arena-replay-") as work, ZipFile(path) as z:
        root = Path(work).resolve()
        program = root / "core-tests"
        executable = z.read(prefix + "core-tests")
        check(hashlib.sha256(executable).hexdigest() == executable_hash,
              "unexpected core-tests executable")
        program.write_bytes(executable)
        program.chmod(0o700)
        failed = replay(program, root, z.read(prefix + "benchmark-store/history.events"),
                        z.read(prefix + "benchmark-store/responses.arena"))
        return measure(program, root) or failed


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zips", nargs="+", type=Path)
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    try:
        findings = [audit(path) for path in args.zips]
    except (ValueError, OSError, KeyError, subprocess.TimeoutExpired) as error:
        parser.error(str(error))
    raise SystemExit(int(any(findings)))
