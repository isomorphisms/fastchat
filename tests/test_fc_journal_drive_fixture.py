#!/usr/bin/env python3
"""Fictional FC archive through the existing D Drive client and loopback fixture.

No Google endpoint or user credential is used. This checks cross-repository
composition, not live Drive authorization, permission inheritance, or storage.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile

from test_fc_journal_archive import fixture

CLOUD_COMMIT = "0d2db199567bcbf5cf33cf25f4d613b68d0a465c"
SERVER_BLOB = "7e83f7e79bec186dfcde4536f9fd48a437487e35"
READER = Path(__file__).resolve().parents[1] / "tools" / "fc_journal_archive.py"
FILES = ("history.events", "responses.arena")


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run(command, env, success=True):
    result = subprocess.run(command, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=15)
    if success:
        require(result.returncode == 0,
                "fictional command failed: " + result.stderr.decode(errors="replace"))
        return json.loads(result.stdout)
    require(result.returncode != 0 and not result.stdout,
            "negative control did not fail without a success result")
    return result.stderr


def fc(env, *arguments, success=True):
    return run([sys.executable, str(READER), *map(str, arguments)], env, success)


def exercise(client, node, server_script):
    server_bytes = server_script.read_bytes()
    require(hashlib.sha1(b"blob " + str(len(server_bytes)).encode() + b"\0"
                        + server_bytes).hexdigest() == SERVER_BLOB,
            "server fixture differs from the pinned upstream source")
    # The fixture child receives an allowlist of runtime variables, never the
    # parent's Google credentials, proxy settings, or account configuration.
    env = {key: os.environ[key] for key in ("PATH", "SystemRoot", "WINDIR")
           if key in os.environ}
    with tempfile.TemporaryDirectory(prefix="fc-drive-fictional-") as temporary:
        root = Path(temporary)
        port_file, log_file = root / "port", root / "requests.ndjson"
        log_file.write_bytes(b"")
        process = subprocess.Popen([str(node), str(server_script), str(port_file), str(log_file)],
                                   env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic() + 5
            while not port_file.exists():
                require(process.poll() is None, "upstream fixture stopped before listening")
                require(time.monotonic() < deadline, "upstream fixture startup timed out")
                time.sleep(0.01)
            port_text = port_file.read_text()
            require(port_text.isdecimal() and 0 < int(port_text) < 65536,
                    "upstream fixture returned an invalid port")
            base = "http://127.0.0.1:" + port_text
            env.update(GOOGLE_ACCESS_TOKEN="SECRET_TOKEN_VALUE",
                       GOOGLE_DRIVE_API_BASE_URL=base + "/drive/v3/",
                       GOOGLE_DRIVE_UPLOAD_BASE_URL=base + "/upload/drive/v3/")

            records, arena, _, _ = fixture()
            # Include a torn suffix and uninterpreted arena bytes: the opaque
            # transfer must preserve them as well as the valid event prefix.
            original = {FILES[0]: b"".join(records) + b"FC03fictional torn tail",
                        FILES[1]: arena}
            source = root / "source"
            source.mkdir(mode=0o700)
            for name, data in original.items():
                (source / name).write_bytes(data)
            (source / "settings").write_text("fictional credential file; exclude")
            archive, receipt_path = root / "fictional.zip", root / "transfer.receipt"
            before = fc(env, "backup", source, archive)
            archive_bytes = archive.read_bytes()
            expected = sha256(archive_bytes)

            publish = [str(client), "archive.put", "--parent", "PRIVATE",
                       "--media", str(archive), "--state", str(receipt_path),
                       "--sha256", expected]
            receipt = run(publish, env)
            require(set(receipt) == {"schema", "api_base", "account", "id", "parent",
                                     "name", "size", "sha256", "version"},
                    "unexpected receipt fields")
            require(receipt["schema"] == "drive-archive-v1"
                    and receipt["account"] == "TEST_ACCOUNT"
                    and receipt["api_base"] == base + "/drive/v3/"
                    and receipt["parent"] == "PRIVATE" and receipt["version"] == "1"
                    and receipt["sha256"] == expected and int(receipt["size"]) == len(archive_bytes),
                    "receipt does not identify the original fictional archive")
            require(json.loads(receipt_path.read_text()) == receipt, "receipt file mismatch")
            require(stat.S_IMODE(receipt_path.stat().st_mode) == 0o600,
                    "receipt is not owner-only")
            require(run(publish, env) == receipt, "repeat publication changed identity")
            requests = [json.loads(line) for line in log_file.read_text().splitlines()]
            uploads = [record for record in requests if record["method"] == "POST"
                       and record["url"].startswith("/upload/")]
            require(len(uploads) == 1, "repeat publication created a second upload")

            # Remove the local ZIP from the client path before restoring to
            # establish that the actual D client's readback supplies the data.
            archive.rename(root / "original-held.zip")
            downloaded = root / "downloaded.zip"
            restore_command = [str(client), "archive.restore", "--state", str(receipt_path),
                               "--output", str(downloaded)]
            require(run(restore_command, env) == receipt, "restore receipt changed")
            require(downloaded.read_bytes() == archive_bytes, "opaque archive bytes changed")
            restored = root / "restored"
            verified = fc(env, "verify", downloaded, "--archive-sha256", receipt["sha256"])
            after = fc(env, "restore", downloaded, restored, "--archive-sha256", receipt["sha256"])
            # A report may gain non-semantic receipt fields; raw file equality
            # below remains the authoritative restoration oracle.
            for report in (before, verified, after):
                require(report["records"] == len(records) and report["torn_tail_bytes"] > 0,
                        "archive reader lost mixed records or torn suffix")
            for name, data in original.items():
                require((restored / name).read_bytes() == data, "restored journal pair differs")
                require((source / name).read_bytes() == data, "source journal pair was modified")
            require(not (restored / "settings").exists(), "credential file entered restored archive")
            for path in (receipt_path, downloaded):
                require(b"SECRET_TOKEN_VALUE" not in path.read_bytes(), "fixture token copied into archive/receipt")

            # The Drive client and portable reader both refuse an occupied output.
            run(restore_command, env, success=False)
            fc(env, "restore", downloaded, restored, "--archive-sha256", expected, success=False)
            require(downloaded.read_bytes() == archive_bytes, "overwrite control changed archive")
            require(all((restored / n).read_bytes() == b for n, b in original.items()),
                    "overwrite control changed restored journal")

            wrong_account = dict(env, GOOGLE_ACCESS_TOKEN="OTHER_FIXTURE_TOKEN")
            wrong_account_output = root / "wrong-account.zip"
            run([str(client), "archive.restore", "--state", str(receipt_path),
                 "--output", str(wrong_account_output)], wrong_account, success=False)
            require(not wrong_account_output.exists(), "wrong account published output")
            for key, value in (("sha256", "0" * 64), ("version", "999")):
                bad_receipt = root / (key + ".receipt")
                bad_receipt.write_text(json.dumps(dict(receipt, **{key: value})))
                refused = root / (key + ".zip")
                run([str(client), "archive.restore", "--state", str(bad_receipt),
                     "--output", str(refused)], env, success=False)
                require(not refused.exists(), "altered receipt published output")

            refused = root / "wrong-reader-digest"
            fc(env, "restore", downloaded, refused, "--archive-sha256", "0" * 64, success=False)
            require(not refused.exists(), "portable reader accepted wrong receipt digest")

            # Rehash a changed, unreferenced arena suffix and rebuild valid ZIP
            # CRCs/manifest. The independently retained whole-ZIP receipt must
            # still reject it; internal consistency alone cannot authenticate it.
            with zipfile.ZipFile(downloaded) as z:
                members = {name: z.read(name) for name in (*FILES, "manifest.json")}
            changed_arena = members[FILES[1]][:-1] + b"X"
            require(changed_arena != members[FILES[1]], "mutation did not change data")
            members[FILES[1]] = changed_arena
            manifest = json.loads(members["manifest.json"])
            manifest["files"][FILES[1]] = {"bytes": len(changed_arena), "sha256": sha256(changed_arena)}
            members["manifest.json"] = json.dumps(manifest, sort_keys=True).encode()
            changed = root / "changed.zip"
            with zipfile.ZipFile(changed, "w", compression=zipfile.ZIP_STORED) as z:
                for name, data in members.items():
                    z.writestr(name, data)
            require(sha256(changed.read_bytes()) != expected, "archive digest mutation failed")
            fc(env, "verify", changed)  # structurally valid, different snapshot
            fc(env, "verify", changed, "--archive-sha256", expected, success=False)
            refused = root / "changed-restore"
            fc(env, "restore", changed, refused, "--archive-sha256", expected, success=False)
            require(not refused.exists(), "rehashed changed archive escaped receipt binding")
            return {"result": "PASS", "scope": "fictional loopback; no live Drive",
                    "cloud_source": CLOUD_COMMIT, "cloud_client_sha256": sha256(client.read_bytes()),
                    "fictional_archive_sha256": expected, "records": len(records),
                    "controls": ["repeat publication", "opaque exact restore", "credential exclusion",
                                 "destination refusal", "account binding", "receipt checksum",
                                 "receipt version", "independent ZIP digest", "rehashed changed archive"]}
        finally:
            process.terminate()
            try:
                process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--drive-client", type=Path, required=True)
    parser.add_argument("--server-script", type=Path, required=True)
    parser.add_argument("--node", default="node")
    args = parser.parse_args()
    os.umask(0o077)
    require(args.drive_client.is_absolute() and args.drive_client.is_file()
            and os.access(args.drive_client, os.X_OK), "supply absolute existing D client")
    require(args.server_script.is_absolute() and args.server_script.is_file(),
            "supply absolute pinned upstream fixture path")
    node = shutil.which(args.node)
    require(node is not None, "Node runtime unavailable")
    print(json.dumps(exercise(args.drive_client, Path(node).resolve(), args.server_script), sort_keys=True))


if __name__ == "__main__":
    main()
