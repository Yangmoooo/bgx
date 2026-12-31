import json
from copy import deepcopy
from datetime import datetime, timezone
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

from process_cleanup import kill_if_present

BINARY = Path(os.environ.get("BGX_BIN", "build/bgx")).resolve()
TRUE = shutil.which("true")

class BgxTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="bgx-test-")
        # getcwd() reports the physical path (e.g. /private/var on macOS, where
        # /var is a symlink), so keep fixture paths physical for comparisons.
        self.base = Path(self.temp.name).resolve()
        self.state = self.base / "state"
        self.cwd = self.base / "project with spaces"
        self.cwd.mkdir()
        self.env = os.environ.copy()
        self.env["BGX_STATE_HOME"] = str(self.state)
        self.env["BGX_TEST_VALUE"] = "inherited value"
        self.groups = set()
        self.followers = []

    def tearDown(self):
        for child in self.followers:
            if child.poll() is None:
                child.kill()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        for pgid in self.groups:
            kill_if_present(pgid, group=True)
        self.temp.cleanup()

    def cli(self, *args, expect=0, cwd=None, env=None, **kwargs):
        result = subprocess.run(
            [str(BINARY), *args], cwd=cwd or self.cwd,
            env=env or self.env, capture_output=True, timeout=15, **kwargs
        )
        self.assertNotIn(b"AddressSanitizer", result.stderr)
        self.assertNotIn(b"runtime error:", result.stderr)
        if expect is not None:
            self.assertEqual(result.returncode, expect, (args, result.stdout, result.stderr))
        return result

    def run_pty(self, *args, cols=None, extra_env=None, expect=0):
        import fcntl
        import pty
        import struct
        import termios
        master, slave = pty.openpty()
        try:
            if cols is not None:
                fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, cols, 0, 0))
            env = dict(self.env, **(extra_env or {}))
            if extra_env is None or "NO_COLOR" not in extra_env:
                env.pop("NO_COLOR", None)
            proc = subprocess.Popen(
                [str(BINARY), *args], cwd=self.cwd, env=env,
                stdout=slave, stderr=subprocess.PIPE,
            )
            os.close(slave)
            slave = -1
            chunks = []
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if select.select([master], [], [], 0.1)[0]:
                    try:
                        data = os.read(master, 4096)
                    except OSError:
                        break
                    if not data:
                        break
                    chunks.append(data)
                elif proc.poll() is not None:
                    break
            _, err = proc.communicate(timeout=5)
            self.assertNotIn(b"AddressSanitizer", err)
            self.assertNotIn(b"runtime error:", err)
            if expect is not None:
                self.assertEqual(proc.returncode, expect, (args, err))
            return b"".join(chunks).replace(b"\r\n", b"\n")
        finally:
            if slave >= 0:
                os.close(slave)
            os.close(master)

    def directory(self, name="web"):
        bitmap = [0] * ((len(name) + 3) // 4)
        for i, char in enumerate(name):
            if "A" <= char <= "Z":
                bitmap[i // 4] |= 1 << (i % 4)
        key = name.lower()
        if any(bitmap):
            key += "." + "".join(format(value, "x") for value in bitmap)
        return self.state / "instances" / key

    def record(self, name="web"):
        return json.loads((self.directory(name) / "meta.json").read_text())

    def log_path(self, name="web"):
        return self.directory(name) / "output.log"

    def stored_record(self, name):
        record = self.track(name)
        return self.directory(name), record

    def save(self, value, name="web"):
        (self.directory(name) / "meta.json").write_text(json.dumps(value))

    def track(self, name="web"):
        record = self.record(name)
        self.groups.add(record["process_identity"]["process_group"])
        return record

    def start(self, name="web", code=None, command="start"):
        if code is None:
            code = "import time; print('ready', flush=True); time.sleep(120)"
        result = self.cli(command, name, "--", sys.executable, "-c", code)
        self.assertEqual(result.stdout, (name + "\n").encode())
        self.assertEqual(result.stderr, b"")
        record = self.track(name)
        self.wait_log(b"ready", name)
        return record

    def make_log(self, contents=b""):
        self.start()
        self.cli("stop", "web")
        path = self.log_path()
        path.write_bytes(contents)
        return path

    def wait_log(self, needle, name="web"):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            path = self.log_path(name)
            if path.exists() and needle in path.read_bytes():
                return path.read_bytes()
            time.sleep(0.02)
        self.fail(f"log never contained {needle!r}")

    def wait_exited(self, name="web"):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            result = self.cli("ls").stdout.decode()
            if any(line.split()[:2] == [name, "exited"] for line in result.splitlines()):
                return
            time.sleep(0.02)
        self.fail("instance did not exit")

    def spawn(self, command):
        child = subprocess.Popen(
            [str(BINARY), *command], env=self.env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0
        )
        self.followers.append(child)
        return child

    def follow(self, *options, name="web"):
        return self.spawn(["log", name, *options, "--follow"])

    def expect_output(self, child, expected, timeout=5):
        data = b""
        deadline = time.monotonic() + timeout
        while len(data) < len(expected):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                self.fail(f"timed out with {data!r} waiting for {expected[len(data):]!r}")
            if not select.select([child.stdout], [], [], remaining)[0]:
                self.fail(f"timed out with {data!r} waiting for {expected[len(data):]!r}")
            chunk = os.read(child.stdout.fileno(), len(expected) - len(data))
            if not chunk:
                self.fail(f"output ended after {data!r} of {expected!r}")
            data += chunk
        self.assertEqual(data, expected)
        return data

    def expect_no_output(self, child, window=0.5):
        if not select.select([child.stdout], [], [], window)[0]:
            return
        extra = os.read(child.stdout.fileno(), 4096)
        if not extra:
            self.fail("follow ended before the viewer was interrupted")
        self.fail(f"unexpected follow output: {extra!r}")

    def stop_follow(self, child):
        child.send_signal(signal.SIGINT)
        out, err = child.communicate(timeout=5)
        self.assertEqual(child.returncode, -signal.SIGINT, (out, err))
        self.assertEqual(out, b"")
        self.assertEqual(err, b"")
        self.followers.remove(child)

    def wait_for_lock(self, child, lock, timeout=5):
        inode = os.fstat(lock.fileno()).st_ino
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if child.poll() is not None:
                self.fail("child finished before the state lock was released")
            if sys.platform == "linux":
                # A blocked flock entry includes an arrow and the waiting PID.
                for line in Path("/proc/locks").read_text().splitlines():
                    fields = line.split()
                    if (len(fields) >= 8 and fields[1:4] == ["->", "FLOCK", "ADVISORY"]
                            and fields[5] == str(child.pid)
                            and fields[6].endswith(f":{inode}")):
                        return
            else:
                status = subprocess.run(["ps", "-o", "stat=", "-p", str(child.pid)],
                                        capture_output=True, timeout=1).stdout.strip()
                if status.startswith(b"S"):
                    return
            time.sleep(0.005)
        self.fail("child did not block on state.lock")

    def test_automatic_names_are_independent_and_work_across_terminals(self):
        children = [self.spawn(["start", "--", "/bin/sleep", "120"]) for _ in range(6)]
        names = []
        for child in children:
            out, err = child.communicate(timeout=10)
            self.assertEqual(child.returncode, 0, err)
            self.assertEqual(err, b"")
            name = out.decode().strip()
            self.assertRegex(name, r"^sleep-[a-z0-9]{4}$")
            self.track(name)
            names.append(name)
        self.assertEqual(len(set(names)), len(names))
        for name in names:
            self.cli("stop", name, cwd=self.base)
            self.log_path(name).write_text(name)
        extra = self.cli("s", "--", "/bin/sleep", "120").stdout.decode().strip()
        self.track(extra)
        self.assertNotIn(extra, names)
        for name in names:
            self.assertEqual(self.cli("log", name).stdout.decode(), name)
        self.cli("stop", extra)
        self.cli("prune")
        self.assertEqual(list((self.state / "instances").iterdir()), [])

    def test_automatic_name_normalization(self):
        examples = [("My.Worker", "my-worker"), ("__Some_CMD", "some_cmd"),
                    ("!中文!", "task"), ("A" * 30, "a" * 24)]
        for filename, prefix in examples:
            program = self.cwd / filename
            program.write_text("#!/bin/sh\nprintf 'ok\\n'\n")
            program.chmod(0o700)
            result = self.cli("start", "--", str(program))
            name = result.stdout.decode().strip()
            self.assertRegex(name, "^" + prefix + r"-[a-z0-9]{4}$")
            self.track(name)
            self.wait_exited(name)
            self.assertEqual(self.cli("log", name).stdout, b"ok\n")

    def test_automatic_launch_failure_reports_its_name(self):
        result = self.cli("start", "--", str(self.base / "missing"), expect=1)
        self.assertEqual(result.stdout, b"")
        name = result.stderr.decode().split(":", 2)[1].strip()
        self.assertRegex(name, r"^missing-[a-z0-9]{4}$")
        self.assertEqual(self.record(name)["state"], "failed")
        info = self.cli("info", name).stdout
        self.assertIn(b"Launch:        failed", info)
        self.assertIn(b"Error:", info)
        self.cli("remove", name)

    def test_name_reuse_discards_old_definition_and_log_even_on_failure(self):
        self.cli("start", "web", "--", "/bin/echo", "old")
        self.track()
        self.wait_exited()
        with self.log_path().open("rb") as previous:
            self.cli("start", "web", "--", "/bin/echo", "new")
            self.track()
            self.wait_exited()
            self.assertEqual(self.cli("log", "web").stdout, b"new\n")
            self.assertEqual(previous.read(), b"old\n")
            self.assertNotEqual(os.fstat(previous.fileno()).st_ino, self.log_path().stat().st_ino)
        self.cli("start", "web", "--", str(self.base / "missing"), expect=1)
        self.assertEqual(self.record()["state"], "failed")
        self.assertEqual(self.cli("log", "web").stdout, b"")
        self.assertEqual(sorted(p.name for p in self.directory().iterdir()), ["meta.json", "output.log"])
        self.cli("start", "web", "--", "/bin/echo", "retry")
        self.track()
        self.wait_exited()
        self.assertEqual(self.cli("log", "web").stdout, b"retry\n")

    def test_reuse_uses_current_directory_and_environment(self):
        code = "import os; print(os.getcwd(), os.environ['BGX_TEST_VALUE'], flush=True)"
        self.cli("start", "web", "--", TRUE)
        self.track()
        self.wait_exited()
        self.cli("start", "web", "--", sys.executable, "-c", code,
                 cwd=self.base, env=dict(self.env, BGX_TEST_VALUE="changed"))
        self.track()
        self.wait_exited()
        self.assertEqual(self.record()["cwd"], str(self.base))
        self.assertEqual(self.cli("log", "web").stdout.decode(), str(self.base) + " changed\n")

    def test_old_and_incomplete_records_are_never_reinterpreted(self):
        self.make_log(b"keep\n")
        original = self.record()
        self.save(dict(original, schema_version=4))
        result = self.cli("info", "web", expect=1)
        self.assertIn(b"unsupported schema version 4 (expected 5)", result.stderr)
        for changes in [{"schema_version": 4}, {"schema_version": 1e300},
                        {"schema_version": -1e300}, {"schema_version": 1.5},
                        {"run_id": ""}, {"run_id": "Z" * 32},
                        {"name": "web"}, {"state": "pending"},
                        {"state": "failed"}, {"state": "started", "process_identity": None},
                        {"launch": "started"}]:
            record = dict(original, **changes)
            self.save(record)
            before = (self.directory() / "meta.json").read_bytes()
            self.cli("start", "web", "--", "/bin/true", expect=1)
            self.cli("stop", "web", expect=1)
            self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
            self.assertEqual(self.log_path().read_bytes(), b"keep\n")
        (self.directory() / "meta.json").unlink()
        self.cli("start", "web", "--", "/bin/true", expect=1)
        self.assertIn(b"unknown", self.cli("list", expect=1).stdout)
        self.cli("rm", "web", "--force")

    def test_rename_keeps_running_process_metadata_and_open_log(self):
        original = self.start()
        before = (self.directory() / "meta.json").read_bytes()
        self.assertNotIn("name", original)
        self.assertEqual(original["schema_version"], 5)
        self.assertRegex(original["run_id"], r"^[0-9a-f]{32}$")
        follower = self.follow()
        self.expect_output(follower, b"ready\n")
        with self.log_path().open("ab", buffering=0) as writer:
            inode = os.fstat(writer.fileno()).st_ino
            self.cli("rename", "web", "Web")
            self.assertFalse(self.directory().exists())
            self.assertEqual((self.directory("Web") / "meta.json").read_bytes(), before)
            self.assertEqual(self.log_path("Web").stat().st_ino, inode)
            self.assertIn(b"Name:          Web", self.cli("info", "Web").stdout)
            self.assertIn(b"running", self.cli("list").stdout)
            writer.write(b"after rename\n")
            self.expect_output(follower, b"after rename\n")
        self.cli("stop", "web", expect=1)
        os.kill(original["process_identity"]["pid"], 0)
        self.cli("rename", "Web", "Web")  # An existing, readable same-name move is a no-op.
        self.cli("stop", "Web")
        self.cli("rename", "Web", "finished")
        self.assertEqual(self.record("finished")["state"], "exited")
        self.assertTrue((self.state / "state.lock").exists())
        self.assertFalse((self.state / "locks").exists())
        self.stop_follow(follower)
        self.cli("rm", "finished")

    def test_rename_automatic_and_failed_runs(self):
        name = self.cli("start", "--", "/bin/sleep", "120").stdout.decode().strip()
        self.track(name)
        self.cli("rename", name, "worker")
        self.cli("stop", "worker")
        self.cli("start", "broken", "--", str(self.base / "missing"), expect=1)
        before = self.record("broken")
        self.cli("rename", "broken", "failure")
        self.assertEqual(self.record("failure"), before)
        self.cli("prune")

    def test_rename_never_overwrites_any_destination(self):
        self.make_log(b"source\n")
        self.start("target")
        for kind in ["running", "exited", "broken", "empty", "symlink"]:
            with self.subTest(kind=kind):
                if kind == "exited":
                    self.cli("stop", "target")
                elif kind == "broken":
                    (self.directory("target") / "meta.json").write_text("{broken")
                elif kind == "empty":
                    self.cli("rm", "target", "--force")
                    self.directory("target").mkdir()
                elif kind == "symlink":
                    self.directory("target").rmdir()
                    self.directory("target").symlink_to(self.cwd)
                self.cli("rename", "web", "target", expect=1)
                self.assertEqual(self.cli("log", "web").stdout, b"source\n")
                self.assertTrue(self.directory("target").exists())

    def test_rename_refuses_missing_invalid_and_stale_sources(self):
        self.cli("rename", "missing", "new", expect=1)
        self.assertFalse(self.state.exists())
        original = self.start()
        for kind in ["stale", "invalid"]:
            changed = deepcopy(original)
            if kind == "stale":
                changed["process_identity"]["start_marker"] += "-wrong"
            self.save(changed)
            if kind == "invalid":
                (self.directory() / "meta.json").write_text("{broken")
            before = (self.directory() / "meta.json").read_bytes()
            self.cli("rename", "web", "new", expect=1)
            self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
            self.assertFalse(self.directory("new").exists())
            os.kill(original["process_identity"]["pid"], 0)
        self.save(original)
        self.cli("stop", "web")

    def test_restart_reuses_name_argv_cwd_and_current_environment(self):
        code = ("import json,os,sys,time; "
                "print(json.dumps([os.getpid(),os.getcwd(),os.environ.get('BGX_TEST_VALUE'),sys.argv[1:]]),flush=True); "
                "time.sleep(120)")
        argv = [sys.executable, "-c", code, "two words", "", "--help"]
        name = self.cli("start", "--", *argv).stdout.decode().strip()
        original = self.track(name)
        self.wait_log(b"inherited value", name)
        with self.log_path(name).open("rb") as old_log:
            result = self.cli("restart", name, cwd=self.base,
                              env=dict(self.env, BGX_TEST_VALUE="new environment"))
            self.assertEqual(result.stdout, (name + "\n").encode())
            current = self.track(name)
            output = json.loads(self.wait_log(b"new environment", name).splitlines()[0])
            self.assertEqual(output[1:], [str(self.cwd), "new environment", ["two words", "", "--help"]])
            self.assertNotEqual(output[0], original["process_identity"]["pid"])
            self.assertEqual(current["argv"], argv)
            self.assertEqual(current["cwd"], str(self.cwd))
            self.assertNotEqual(os.fstat(old_log.fileno()).st_ino, self.log_path(name).stat().st_ino)
            self.assertIn(b"inherited value", old_log.read())
        with self.assertRaises(ProcessLookupError):
            os.kill(original["process_identity"]["pid"], 0)
        self.cli("stop", name)

    def test_missing_names_do_not_create_state_or_change_permissions(self):
        dirs = [self.state, self.state / "instances"]
        for count in range(len(dirs) + 1):
            root = self.base / f"case-{count}"
            env = dict(self.env, BGX_STATE_HOME=str(root))
            existing = [root / path.relative_to(self.state) for path in dirs[:count]]
            for directory in existing:
                directory.mkdir()
                directory.chmod(0o750)
            for args in [("stop", "missing"), ("rm", "missing"), ("remove", "--force", "missing"),
                         ("restart", "missing"), ("log", "missing", "--clear"),
                         ("rename", "missing", "other"), ("rename", "missing", "missing")]:
                with self.subTest(layout=count, args=args):
                    result = self.cli(*args, env=env, expect=0 if "--force" in args else 1)
                    if "--force" not in args:
                        self.assertIn(b"bgx: missing: instance not found", result.stderr)
                    self.assertEqual(root.exists(), bool(existing))
                    self.assertEqual(set(root.rglob("*")), set(existing[1:]))
                    for directory in existing:
                        self.assertEqual(directory.stat().st_mode & 0o777, 0o750)
        self.cli("start", "missing", "--", TRUE)
        self.cli("stop", "missing")
        self.cli("rm", "missing")
        self.assertTrue((self.state / "state.lock").exists())
        self.cli("rename", "missing", "other", expect=1)
        self.assertFalse((self.state / "locks").exists())

    def test_batch_restart_preserves_working_directories_and_continues_after_error(self):
        other = self.base / "other project"
        other.mkdir()
        code = "import os,time; print(os.getcwd(),flush=True); time.sleep(120)"
        originals = {}
        for name, cwd in [("worker", self.cwd), ("Worker", other)]:
            self.cli("start", name, "--", sys.executable, "-c", code, cwd=cwd)
            originals[name] = self.track(name)["process_identity"]
            self.wait_log(os.fsencode(cwd), name)
        self.cli("stop", "Worker")

        result = self.cli("restart", "worker", "missing", "Worker", expect=1,
                          cwd=self.base, env=dict(self.env, BGX_STATE_HOME="state"))
        for name, cwd in [("worker", self.cwd), ("Worker", other)]:
            current = self.track(name)
            self.assertNotEqual(current["process_identity"], originals[name])
            self.assertEqual(current["cwd"], str(cwd))
            self.assertEqual(self.wait_log(os.fsencode(cwd), name), os.fsencode(cwd) + b"\n")
        self.assertEqual(result.stdout, b"worker\nWorker\n")
        self.assertEqual(result.stderr, b"bgx: missing: instance not found\n")
        self.cli("stop", "worker", "Worker")

    def test_restart_directory_failure_leaves_running_process_and_log(self):
        original = self.start()
        before = (self.directory() / "meta.json").read_bytes()
        log = self.log_path().read_bytes()
        self.cwd.rename(self.base / "moved-project")
        result = self.cli("restart", "web", cwd=self.base, expect=1)
        self.assertIn(b"recorded working directory", result.stderr)
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
        self.assertEqual(self.log_path().read_bytes(), log)
        os.kill(original["process_identity"]["pid"], 0)
        self.cli("stop", "web", cwd=self.base)

    def test_restart_after_exit_failure_and_rename_uses_current_path(self):
        script = self.cwd / "worker"
        script.write_text("#!/bin/sh\nprintf 'old\\n'\n")
        script.chmod(0o700)
        self.cli("start", "web", "--", "worker", env=dict(self.env, PATH=str(self.cwd)))
        self.track()
        self.wait_exited()
        self.cli("rename", "web", "Web")
        result = self.cli("restart", "Web", env=dict(self.env, PATH=str(self.base)), expect=1)
        self.assertIn(b"execute worker", result.stderr)
        self.assertEqual(self.record("Web")["state"], "failed")
        self.assertEqual(self.cli("log", "Web").stdout, b"")
        self.assertIn(b"execute worker", self.cli("info", "Web").stdout)
        new_script = self.base / "worker"
        new_script.write_text("#!/bin/sh\nprintf 'new\\n'\n")
        new_script.chmod(0o700)
        self.cli("restart", "Web", env=dict(self.env, PATH=str(self.base)))
        self.track("Web")
        self.wait_exited("Web")
        self.assertEqual(self.cli("log", "Web").stdout, b"new\n")
        self.cli("rm", "Web")

    def test_restart_relative_program_and_state_root_and_explicit_env(self):
        script = self.cwd / "worker"
        script.write_text("#!/bin/sh\nprintf '%s\\n' \"$BGX_TEST_VALUE\"\n")
        script.chmod(0o700)
        self.cli("start", "web", "--", "env", "BGX_TEST_VALUE=fixed", "./worker")
        self.track()
        self.wait_exited()
        self.cli("restart", "web", cwd=self.base,
                 env=dict(self.env, BGX_STATE_HOME="state", BGX_TEST_VALUE="changed"))
        self.track()
        self.wait_exited()
        self.assertEqual(self.cli("log", "web").stdout, b"fixed\n")
        self.assertFalse((self.cwd / "state").exists())

    def test_restart_rejects_unsafe_records_and_extra_arguments(self):
        original = self.start()
        for args in [("restart",), ("restart", "web", "web"), ("restart", "web", "bad.name"),
                     ("restart", "web", "--all"),
                     ("restart", "--all"), ("restart", "web", "--", TRUE)]:
            self.cli(*args, expect=2)
        self.cli("restart", "web", "--help")
        self.assertEqual(self.record(), original)
        for kind in ["stale", "invalid"]:
            value = deepcopy(original)
            if kind == "stale":
                value["process_identity"]["start_marker"] += "-wrong"
            self.save(value)
            if kind == "invalid":
                (self.directory() / "meta.json").write_text("{broken")
            before = (self.directory() / "meta.json").read_bytes()
            self.cli("restart", "web", expect=1)
            self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
            os.kill(original["process_identity"]["pid"], 0)
        self.save(original)
        self.cli("stop", "web")

    def test_stop_all_preserves_records_and_logs(self):
        self.start("web")
        self.start("Web")
        self.start("ended")
        self.cli("stop", "ended")
        self.cli("start", "failed", "--", str(self.base / "missing"), expect=1)
        before = {name: (self.record(name), self.log_path(name).read_bytes())
                  for name in ["web", "Web", "ended", "failed"]}
        result = self.cli("stop", "--all")
        self.assertEqual(result.stdout, b"")
        self.assertEqual(result.stderr, b"")
        for name, (record, log) in before.items():
            if record["state"] == "started":
                record["state"] = "exited"
            self.assertEqual(self.record(name), record)
            self.assertEqual(self.log_path(name).read_bytes(), log)
        self.cli("stop", "--all")  # Idempotent.

    def test_stop_all_empty_state_and_invalid_arguments_have_no_side_effects(self):
        self.cli("stop", "--all")
        self.assertFalse(self.state.exists())
        for args in [("stop", "--all", "web"), ("stop", "web", "--all"),
                     ("stop", "--all", "--all"), ("stop", "--all", "--force"),
                     ("rm", "--all")]:
            self.cli(*args, expect=2)
        self.assertFalse(self.state.exists())
        (self.state / "instances").mkdir(parents=True)
        self.cli("stop", "--all")
        self.assertFalse((self.state / "state.lock").exists())
        self.start()
        before = self.record()
        self.cli("stop", "--all", "web", expect=2)
        self.cli("stop", "--all", "--help")
        self.assertEqual(self.record(), before)
        self.assertIn(b"running", self.cli("info", "web").stdout)

    def test_stop_all_continues_past_unsafe_records(self):
        for name in ["aaa", "broken", "stale", "zzz"]:
            self.start(name)
        originals = {name: self.record(name) for name in ["broken", "stale"]}
        (self.directory("broken") / "meta.json").write_text("{broken")
        stale = deepcopy(originals["stale"])
        stale["process_identity"]["start_marker"] += "-wrong"
        self.save(stale, "stale")
        result = self.cli("stop", "--all", expect=1)
        for name, record in originals.items():
            self.assertIn(f"bgx: {name}:".encode(), result.stderr)
            os.kill(record["process_identity"]["pid"], 0)
        self.assertEqual(self.record("aaa")["state"], "exited")
        self.assertEqual(self.record("zzz")["state"], "exited")

    def test_stop_all_enumeration_failure_stops_nothing(self):
        self.start()
        (self.state / "instances/bad.name").mkdir()
        result = self.cli("stop", "--all", expect=1)
        self.assertIn(b"bad.name", result.stderr)
        self.assertIn(b"running", self.cli("info", "web").stdout)

    def test_stop_all_uses_selected_state_directory(self):
        self.start()
        other = self.base / "other-state"
        env = dict(self.env, BGX_STATE_HOME=str(other))
        self.cli("start", "other", "--", "/bin/sleep", "120", env=env)
        path = other / "instances/other/meta.json"
        record = json.loads(path.read_text())
        self.groups.add(record["process_identity"]["pid"])
        self.cli("stop", "--all", env=env)
        self.assertEqual(json.loads(path.read_text())["state"], "exited")
        self.assertIn(b"running", self.cli("info", "web").stdout)

    def test_batch_stop_and_remove_continue_after_named_errors(self):
        self.start("one")
        stale = self.start("stale")
        changed = deepcopy(stale)
        changed["process_identity"]["start_marker"] += "-wrong"
        self.save(changed, "stale")
        self.start("two")
        result = self.cli("stop", "one", "missing", "stale", "two", expect=1)
        self.assertIn(b"bgx: missing:", result.stderr)
        self.assertIn(b"bgx: stale:", result.stderr)
        self.assertEqual(self.record("one")["state"], "exited")
        self.assertEqual(self.record("two")["state"], "exited")
        os.kill(stale["process_identity"]["pid"], 0)
        result = self.cli("rm", "one", "missing", "stale", "two", expect=1)
        self.assertIn(b"bgx: missing:", result.stderr)
        self.assertFalse((self.state / "locks").exists())
        self.assertFalse(self.directory("one").exists())
        self.assertFalse(self.directory("two").exists())
        self.assertTrue(self.directory("stale").exists())
        self.save(stale, "stale")
        self.cli("stop", "stale")

    def test_batch_force_applies_to_all_names_without_signals(self):
        for position in range(3):
            one, two = self.start("one"), self.start("two")
            args = ["one", "two"]
            args.insert(position, "--force")
            self.cli("rm", *args)
            for name, record in [("one", one), ("two", two)]:
                self.assertFalse(self.directory(name).exists())
                os.kill(record["process_identity"]["pid"], 0)

    def test_batch_syntax_errors_do_not_partially_mutate(self):
        self.start("one")
        for args in [("stop", "one", "bad.name"), ("stop", "one", "--force"),
                     ("rm", "one", "--force", "bad/name"),
                     ("rm", "--force", "one", "--force")]:
            self.cli(*args, expect=2)
            self.assertIn(b"running", self.cli("info", "one").stdout)
        for args in [("rename",), ("rename", "one"), ("rename", "one", "new", "extra"),
                     ("rename", "one", "bad.name")]:
            self.cli(*args, expect=2)
        self.cli("stop", "one", "one")
        self.cli("rm", "one")

    def test_task_error_context_is_not_repeated(self):
        original = self.start()
        result = self.cli("rm", "web", expect=1)
        self.assertEqual(result.stderr, b"bgx: web: is running; stop it before removing\n")
        result = self.cli("start", "web", "--", TRUE, expect=1)
        self.assertEqual(result.stderr, b"bgx: web: is running; stop it before reusing its name\n")
        for command in ["stop", "rm", "restart", "info", "log"]:
            result = self.cli(command, "missing", expect=1)
            self.assertEqual(result.stderr, b"bgx: missing: instance not found\n")
        self.assertEqual(self.cli("rename", "missing", "new", expect=1).stderr,
                         b"bgx: missing: instance not found\n")
        stale = deepcopy(original)
        stale["process_identity"]["start_marker"] += "-wrong"
        self.save(stale)
        for args in [("stop", "web"), ("stop", "--all"), ("rm", "web"),
                     ("restart", "web"), ("rename", "web", "new")]:
            result = self.cli(*args, expect=1)
            self.assertTrue(result.stderr.startswith(b"bgx: web: has stale identity;"), result.stderr)
            self.assertIn(b"bgx remove web --force", result.stderr)
        self.save(original)
        self.cli("stop", "web")
        invalid = dict(self.record(), schema_version=999)
        self.save(invalid)
        for args in [("info", "web"), ("log", "web"), ("start", "web", "--", TRUE),
                     ("rm", "web"), ("list",), ("prune",)]:
            result = self.cli(*args, expect=1)
            self.assertIn(b"bgx: web: invalid, unsupported or incomplete record\n", result.stderr)

    def test_invalid_arguments(self):
        for args in [
            ("web", "--", "true"), ("run", "web", "--", "true"),
            ("start",), ("start", "web"), ("start", "web", "true"),
            ("start", "web", "--"), ("start", "web", "--", ""),
            ("start", "../escape", "--", "true"),
            ("start", "Écho", "--", "true"),
            ("start", "a" * 129, "--", "true"),
            ("ls", "extra"), ("rm", "--force"),
            ("log", "web", "-f", "--tail"), ("log", "web", "--follow", "--follow"),
            ("log", "web", "--follow=1"), ("log", "-f"), ("log", "--follow", "--tail", "1"),
            ("log", "web", "--tail", "1", "-f", "extra"),
            ("info",), ("info", "web", "extra"), ("info", "../escape"), ("info", "web", "--quiet"),
            ("info", "web", "--json", "--json"),
            ("list", "--json", "--quiet"), ("ls", "-q", "--json"),
            ("list", "--json", "--json"), ("list", "-q", "--quiet"),
            ("log", "web", "--path", "--clear"), ("log", "web", "-p", "-f"),
            ("log", "web", "--path", "--tail", "1"), ("log", "web", "-p", "--path"),
            ("restart",), ("restart", "web", "bad/name"), ("restart", "web", "--", "true"),
            ("replace", "web"), ("replace", "web", "--"), ("replace", "web", "--", ""),
            ("replace", "../escape", "--", "true"), ("replace", "web", "true"),
            ("forget", "web"),
            ("prune", "web"), ("prune", "--dry-run", "web"),
            ("prune", "--dry-run", "--dry-run"), ("prune", "--force"),
            ("completion", "bash"), ("logpath", "web"), ("ps",), ("logs", "web"),
            ("-v",), ("up", "web", "--", "true"), ("down", "web"),
        ]:
            with self.subTest(args=args):
                self.cli(*args, expect=2)

    def test_empty_list_does_not_create_state(self):
        default = self.cli("ls").stdout
        self.assertIn(b"NAME", default)
        self.assertEqual(self.cli("ls", "--running").stdout, default)
        self.assertEqual(self.cli("ls", "--json").stdout, b"[]\n")
        self.assertEqual(self.cli("ls", "--running", "--json").stdout, b"[]\n")
        self.assertEqual(self.cli("ls", "-q").stdout, b"")
        self.assertEqual(self.cli("ls", "--running", "--quiet").stdout, b"")
        self.assertFalse(self.state.exists())

    def test_argument_errors_explain_cause_and_show_local_usage(self):
        cases = [
            (("log", "web", "--tail"), "--tail requires a value", "log"),
            (("log", "web", "--tail", "-1"), "--tail requires a nonnegative integer", "log"),
            (("log", "web", "--foo"), "unknown option: --foo", "log"),
            (("log", "web", "-f", "--follow"), "duplicate option: --follow", "log"),
            (("log", "web", "--tail", "1", "--tail", "2"), "duplicate option: --tail", "log"),
            (("rm", "web", "--force", "--force"), "duplicate option: --force", "remove"),
            (("prune", "--dry-run", "--dry-run"), "duplicate option: --dry-run", "prune"),
            (("stop",), "missing task name", "stop"),
            (("info", "web", "extra"), "unexpected argument: extra", "info"),
            (("ls", "extra"), "unexpected argument: extra", "list"),
            (("ls", "--running", "--running"), "duplicate option: --running", "list"),
            (("version", "extra"), "unexpected argument: extra", "version"),
            (("start", "--"), "missing program after '--'", "start"),
            (("start", "web", "true"), "expected '--' before program", "start"),
            (("start", "web", "--"), "missing program after '--'", "start"),
            (("help", "missing"), "unknown command: missing", "help"),
        ]
        for args, message, command in cases:
            with self.subTest(args=args):
                result = self.cli(*args, expect=2)
                self.assertEqual(result.stdout, b"")
                self.assertIn(f"bgx: {message}\n".encode(), result.stderr)
                usages = [line.strip() for line in result.stderr.splitlines() if line.startswith(b"  bgx ")]
                self.assertEqual(len(usages), 1)
                self.assertEqual(usages[0].split()[1], command.encode())
        self.assertIn(b"unknown command: missing", self.cli("missing", expect=2).stderr)
        self.assertFalse(self.state.exists())

    def test_help_anywhere_before_separator_has_no_task_side_effects(self):
        cases = [("log", ["web", "--tail", "10", "-f"]), ("log", ["web", "--tail"]),
                 ("start", ["web"]), ("s", ["web"]),
                 ("stop", ["web"]), ("info", ["web"]),
                 ("remove", ["web", "--force"]), ("prune", ["--dry-run"]),
                 ("list", []), ("version", [])]
        for command, arguments in cases:
            expected = self.cli("help", command).stdout
            for option in ["-h", "--help"]:
                for position in range(len(arguments) + 1):
                    args = [command, *arguments[:position], option, *arguments[position:]]
                    with self.subTest(args=args):
                        self.assertEqual(self.cli(*args).stdout, expected)
        self.assertFalse(self.state.exists())
        self.start()
        before = (self.directory() / "meta.json").read_bytes()
        for command in ["stop", "remove", "start"]:
            self.cli(command, "web", "--help")
        self.cli("prune", "--help")
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
        self.assertIn(b"running", self.cli("list").stdout)

    def test_program_help_flags_after_separator_are_forwarded(self):
        forwarded = ["--help", "-h", "--tail", "--force", "", "--"]
        code = "import json,sys; print(json.dumps(sys.argv[1:]),flush=True)"
        for command in ["start", "s"]:
            self.cli(command, "web", "--", sys.executable, "-c", code, *forwarded)
            self.track()
            self.wait_exited()
            self.assertEqual(json.loads(self.cli("log", "web").stdout), forwarded)
            self.assertEqual(self.record()["argv"][-len(forwarded):], forwarded)

    def test_list_continues_after_invalid_records(self):
        self.start("aaa")
        self.start("bbb")
        self.start("ccc")
        meta = self.directory("bbb") / "meta.json"
        for contents in ["{broken", '{"schema_version": 999}']:
            with self.subTest(contents=contents):
                meta.write_text(contents)
                result = self.cli("list", expect=1)
                rows = [line.split() for line in result.stdout.decode().splitlines()[1:]]
                self.assertEqual([row[0] for row in rows], ["aaa", "bbb", "ccc"])
                self.assertEqual(rows[0][1], "running")
                self.assertEqual(rows[1], ["bbb", "unknown", "-", "-", "-", "-"])
                self.assertEqual(rows[2][1], "running")
                self.assertIn(b"bgx: bbb:", result.stderr)
                self.assertIn(b"invalid", result.stderr)
                self.assertEqual(meta.read_text(), contents)

    def test_list_skips_invalid_directory_names_and_reports_each_one(self):
        self.start("worker")
        self.cli("start", "done", "--", TRUE)
        self.cli("stop", "done")
        for key in ["bad.name", "wrong~key"]:
            (self.state / "instances" / key).mkdir()
        for args, expected in [(("list",), [b"done", b"worker"]), (("ls", "--running"), [b"worker"])]:
            result = self.cli(*args, expect=1)
            self.assertEqual([row.split()[0] for row in result.stdout.splitlines()[1:]], expected)
            self.assertIn(b"bad.name", result.stderr)
            self.assertIn(b"wrong~key", result.stderr)

    def test_list_running_filters_by_status_and_preserves_read_errors(self):
        self.start("live")
        self.start("done")
        self.cli("stop", "done")
        original = self.start("unconfirmed")
        stale = dict(original, process_identity=dict(original["process_identity"], start_marker="wrong"))
        self.save(stale, "unconfirmed")
        rows = [line.split()[:2] for line in self.cli("list").stdout.decode().splitlines()[1:]]
        self.assertEqual(rows, [["done", "exited"], ["live", "running"], ["unconfirmed", "stale"]])
        rows = [line.split()[:2] for line in self.cli("list", "--running").stdout.decode().splitlines()[1:]]
        self.assertEqual(rows, [["live", "running"]])
        (self.directory("unconfirmed") / "meta.json").write_text("{broken")
        result = self.cli("ls", "--running", expect=1)
        self.assertIn(b"bgx: unconfirmed:", result.stderr)
        self.assertEqual([line.split()[:2] for line in result.stdout.splitlines()[1:]], [[b"live", b"running"]])

    def test_info_shows_recorded_fields_and_local_time(self):
        self.cli("start", "Web", "--", "/bin/sleep", "120")
        directory, record = self.stored_record("Web")
        record["started_at"] = "2026-01-02T03:04:05Z"
        meta = directory / "meta.json"
        meta.write_text(json.dumps(record))
        before = meta.read_bytes()
        for zone, expected in [("UTC0", "2026-01-02 03:04:05 +0000"),
                               ("CST-8", "2026-01-02 11:04:05 +0800"),
                               ("EST5", "2026-01-01 22:04:05 -0500")]:
            with self.subTest(zone=zone):
                result = self.cli("info", "Web", env=dict(self.env, TZ=zone))
                self.assertEqual(result.stderr, b"")
                fields = dict(line.split(":", 1) for line in result.stdout.decode().splitlines())
                fields = {key: value.strip() for key, value in fields.items()}
                self.assertEqual(fields["Name"], "Web")
                self.assertEqual(fields["Status"], "running")
                self.assertEqual(fields["Recorded PID"], str(record["process_identity"]["pid"]))
                self.assertEqual(fields["Recorded PGID"], str(record["process_identity"]["process_group"]))
                self.assertEqual(fields["Leader"], "running")
                self.assertEqual(fields["Started"], expected)
                self.assertRegex(fields["Uptime"], r"^(?:[1-9]\d*d )?\d{2}:\d{2}:\d{2}$")
                self.assertEqual(fields["Directory"], json.dumps(str(self.cwd)))
                self.assertEqual(fields["Command"], "/bin/sleep 120")
                self.assertEqual(Path(fields["Log"]).parent, directory)
                self.assertEqual(Path(fields["Log"]).name, "output.log")
                self.assertNotIn("Reason", fields)
                self.assertEqual(meta.read_bytes(), before)
        self.cli("stop", "Web")
        result = self.cli("info", "Web")
        fields = {key: value.strip() for key, value in
                  (line.split(":", 1) for line in result.stdout.decode().splitlines())}
        self.assertEqual(fields["Status"], "exited")
        self.assertEqual(fields["Uptime"], "-")
        self.assertEqual(fields["Recorded PID"], str(record["process_identity"]["pid"]))

    def test_info_explains_stale_without_mutating_records(self):
        original = self.start()
        changed = deepcopy(original)
        changed["process_identity"]["start_marker"] += "-wrong"
        self.save(changed)
        before = (self.directory() / "meta.json").read_bytes()
        fields = {key: value.strip() for key, value in
                  (line.split(":", 1) for line in self.cli("info", "web").stdout.decode().splitlines())}
        self.assertEqual(fields["Status"], "stale")
        self.assertEqual(fields["Launch"], "started")
        self.assertIn("Reason", fields)
        self.assertEqual(fields["Recorded PID"], str(original["process_identity"]["pid"]))
        self.cli("stop", "web", expect=1)
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
        os.kill(original["process_identity"]["pid"], 0)
        self.save(original)
        self.cli("stop", "web")

    def test_info_missing_and_invalid_records_report_named_errors(self):
        result = self.cli("info", "missing", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"bgx: missing: instance not found", result.stderr)
        self.assertFalse(self.state.exists())
        self.make_log()
        meta = self.directory() / "meta.json"
        for contents in ["{broken", '{"schema_version": 999}']:
            meta.write_text(contents)
            result = self.cli("info", "web", expect=1)
            self.assertEqual(result.stdout, b"")
            self.assertIn(b"web", result.stderr)
            self.assertIn(b"invalid", result.stderr)
            self.assertEqual(meta.read_text(), contents)
        result = self.cli("info", "missing", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertFalse((self.state / "locks").exists())

    def test_info_is_readonly_and_works_with_or_without_state_lock(self):
        import fcntl
        self.make_log()
        meta = self.directory() / "meta.json"
        lock_file = self.state / "state.lock"
        before = meta.read_bytes()
        with lock_file.open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            self.assertIn(b"exited", self.cli("info", "web").stdout)
        (self.log_path()).unlink()  # Info does not require a log to exist.
        directories = [self.state, self.state / "instances", self.directory()]
        for remove_lock in [False, True]:
            if remove_lock:
                lock_file.unlink()
            try:
                if not remove_lock:
                    lock_file.chmod(0o400)
                for directory in directories:
                    directory.chmod(0o500)
                meta.chmod(0o400)
                self.assertIn(b"exited", self.cli("info", "web").stdout)
                self.assertEqual(lock_file.exists(), not remove_lock)
                self.assertEqual(meta.read_bytes(), before)
                self.assertEqual(meta.stat().st_mode & 0o777, 0o400)
                for directory in directories:
                    self.assertEqual(directory.stat().st_mode & 0o777, 0o500)
            finally:
                for directory in directories:
                    directory.chmod(0o700)
                meta.chmod(0o600)
                if lock_file.exists():
                    lock_file.chmod(0o600)

    def test_confirmed_completion_never_rechecks_historical_identity(self):
        unrelated = self.start("other")
        for operation in ["stop", "rm", "start"]:
            with self.subTest(operation=operation):
                self.start()
                self.cli("stop", "web")
                ended = self.record()
                ended["process_identity"] = deepcopy(unrelated["process_identity"])
                ended["process_identity"]["start_marker"] += "-historical"
                self.save(ended)
                before = (self.directory() / "meta.json").read_bytes()
                self.assertIn(b"Status:        exited", self.cli("info", "web").stdout)
                self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
                if operation == "start":
                    self.start()
                    self.wait_log(b"ready")
                    self.assertEqual(self.record()["state"], "started")
                    self.cli("stop", "web")
                else:
                    self.cli(operation, "web")
                    if operation == "stop":
                        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
                os.kill(unrelated["process_identity"]["pid"], 0)
                if self.directory().exists():
                    self.cli("rm", "web", "--force")
        self.cli("stop", "other")

    def test_conflicting_or_invalid_completion_markers_are_rejected(self):
        original = self.start()
        for changes in [{"state": "pending"}, {"state": "failed"},
                        {"state": 1}, {"state": "exited", "exited": True}]:
            with self.subTest(changes=changes):
                record = deepcopy(original)
                record.update(changes)
                self.save(record)
                before = (self.directory() / "meta.json").read_bytes()
                self.cli("info", "web", expect=1)
                self.cli("stop", "web", expect=1)
                self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
                os.kill(original["process_identity"]["pid"], 0)
        self.save(original)
        self.cli("stop", "web")

    def test_help_and_aliases(self):
        general = self.cli("help").stdout
        self.assertIn(b"bgx start [NAME]", general)
        for args in [(), ("-h",), ("--help",)]:
            self.assertEqual(self.cli(*args).stdout, general)
        commands = {"start": ["s"], "restart": [], "stop": [], "rename": [],
                    "list": ["ls"], "info": [], "remove": ["rm"],
                    "prune": [], "log": [], "help": ["-h", "--help"], "version": ["-V", "--version"]}
        for command, aliases in commands.items():
            with self.subTest(command=command):
                specific = self.cli("help", command).stdout
                self.assertNotEqual(specific, general)
                self.assertIn(specific.splitlines()[0], general)
                self.assertIn(f"bgx {command}".encode(), specific)
                for name in [command, *aliases]:
                    for args in [("help", name), (name, "-h"), (name, "--help")]:
                        self.assertEqual(self.cli(*args).stdout, specific, args)
        for alias in commands["help"]:
            self.assertEqual(self.cli(alias, "log").stdout, self.cli("help", "log").stdout)
        version = self.cli("version").stdout
        self.assertTrue(version.startswith(b"bgx "))
        for alias in commands["version"]:
            self.assertEqual(self.cli(alias).stdout, version)
        self.assertNotIn(b"bgx start", self.cli("help", "log").stdout)
        self.assertIn(b"--tail N", self.cli("help", "log").stdout)
        self.assertIn(b"-n|--tail N", self.cli("help", "log").stdout)
        self.assertIn(b"--follow", self.cli("help", "log").stdout)
        self.assertIn(b"--dry-run", self.cli("help", "prune").stdout)
        self.assertIn(b"log size", self.cli("help", "info").stdout)
        self.assertLessEqual(max(len(line) for line in general.splitlines()), 110)
        self.cli("help", "missing", expect=2)
        self.assertFalse(self.state.exists())

    def test_command_aliases_manage_same_task(self):
        for removal in ["remove", "rm"]:
            self.start(command="s")
            self.cli(removal, "web", expect=1)
            self.cli("stop", "web")
            listed = self.cli("list").stdout
            self.assertIn(b"web", listed)
            self.assertEqual(self.cli("ls").stdout, listed)
            self.assertEqual(self.cli("log", "web", "--tail", "1").stdout, b"ready\n")
            self.cli(removal, "web")
            self.assertFalse(self.directory().exists())

    def test_stop_preserves_launch_metadata_and_records_completion(self):
        original = self.start()
        log_path = self.log_path()
        log = log_path.read_bytes()
        self.cli("stop", "web")
        stopped = self.record()
        self.assertEqual(stopped.get("process_identity"), original["process_identity"])
        self.assertEqual(stopped["state"], "exited")
        for key, value in original.items():
            if key != "state":
                self.assertEqual(stopped[key], value, key)
        self.assertEqual(log_path.read_bytes(), log)
        saved = (self.directory() / "meta.json").read_bytes()
        self.cli("stop", "web")
        self.assertEqual((self.directory() / "meta.json").read_bytes(), saved)
        self.assertIn(b"exited", self.cli("list").stdout)

    def test_stopped_name_can_be_reused_and_removed(self):
        previous = None
        for _ in range(3):
            result = self.cli("s", "web", "--", "/bin/sleep", "120")
            self.assertEqual(result.stdout, b"web\n")
            current = self.track()["process_identity"]["pid"]
            self.assertNotEqual(current, previous)
            row = self.cli("list").stdout.decode().splitlines()[1].split()
            self.assertEqual(row[:4], ["web", "running", str(current), str(current)])
            self.cli("stop", "web")
            self.assertEqual(self.record()["state"], "exited")
            previous = current
        self.cli("rm", "web")
        self.assertFalse(self.directory().exists())

    @unittest.skipUnless(sys.platform == "linux" and os.geteuid() != 0,
                         "requires a non-root Linux process")
    def test_stop_with_unreaped_root_does_not_become_stale(self):
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
        previous = ctypes.c_int()
        self.assertEqual(libc.prctl(37, ctypes.byref(previous), 0, 0, 0), 0)  # GET_CHILD_SUBREAPER
        self.assertEqual(libc.prctl(36, 1, 0, 0, 0), 0)  # SET_CHILD_SUBREAPER
        pid = None
        try:
            pid = self.start()["process_identity"]["pid"]
            # Adopt the target when bgx exits. Keeping it unreaped makes the
            # /proc ownership change during exit deterministic, without PID reuse.
            self.cli("stop", "web")
            self.assertIn(b"exited", self.cli("list").stdout)
            self.cli("rm", "web")
            self.assertFalse(self.directory().exists())
        finally:
            if pid is not None:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
                self.groups.discard(pid)
            self.assertEqual(libc.prctl(36, previous.value, 0, 0, 0), 0)

    @unittest.skipUnless(sys.platform == "linux" and os.geteuid() != 0,
                         "requires a non-root Linux process")
    def test_nondumpable_task_uses_effective_uid_not_proc_owner(self):
        record = self.start(code=(
            "import ctypes,time;"
            "libc=ctypes.CDLL(None);"
            "assert libc.prctl(4,0,0,0,0)==0;"  # PR_SET_DUMPABLE
            "print('ready',flush=True);time.sleep(120)"
        ))
        self.assertEqual(os.stat(f"/proc/{record['process_identity']['pid']}/stat").st_uid, 0)
        self.assertIn(b"running", self.cli("list").stdout)
        self.cli("stop", "web")
        self.cli("rm", "web")

    def test_names_can_be_subcommands(self):
        for name in ["start", "s", "restart", "replace", "stop", "list", "ls", "ps", "info",
                     "remove", "rm", "prune", "log", "logs", "help", "version"]:
            self.start(name)
            self.cli("stop", name)
            self.cli("rm", name)

    def test_case_sensitive_names_remain_independent(self):
        names = ["web", "Web", "WEB", "wEb"]
        stored = {}
        for name in names:
            self.cli("s", name, "--", "/bin/sleep", "120")
            path, record = self.stored_record(name)
            stored[name] = (path, record)
            (path / "output.log").write_bytes((name + "\n").encode())
        # Storage keys must remain distinct even when the filesystem folds case.
        self.assertEqual(len({p.name.casefold() for p, _ in stored.values()}), len(names))
        self.assertTrue((self.state / "state.lock").exists())
        self.assertFalse((self.state / "locks").exists())
        rows = [line.split() for line in self.cli("list").stdout.decode().splitlines()[1:]]
        self.assertEqual([row[0] for row in rows], sorted(names))
        self.assertTrue(all(row[1] == "running" for row in rows))
        for name in names:
            self.assertEqual(self.cli("log", name).stdout, (name + "\n").encode())
        self.cli("s", "Web", "--", "/bin/sleep", "120", expect=1)
        self.cli("stop", "Web")
        self.cli("start", "Web", "--", "/bin/sleep", "120")
        _, restarted = self.stored_record("Web")
        self.assertNotEqual(restarted["process_identity"]["pid"], stored["Web"][1]["process_identity"]["pid"])
        self.assertEqual(self.cli("log", "Web").stdout, b"")
        self.cli("rm", "WEB", "--force")
        self.assertFalse(stored["WEB"][0].exists())
        os.kill(stored["WEB"][1]["process_identity"]["pid"], 0)
        for name in ["web", "wEb"]:
            self.assertEqual(self.cli("log", name).stdout, (name + "\n").encode())
            os.kill(stored[name][1]["process_identity"]["pid"], 0)
        for name in ["web", "Web", "wEb"]:
            self.cli("stop", name)
            self.cli("rm", name)
        self.assertEqual(len(self.cli("list").stdout.decode().splitlines()), 1)

    def test_case_sensitive_names_preserve_length_limit(self):
        names = ["A" * 128, "a" * 128, "A" + "0_-" * 42 + "Z", "a" + "0_-" * 42 + "z"]
        for name in names:
            self.cli("s", name, "--", "/bin/sleep", "120")
            path, _ = self.stored_record(name)
            self.assertLessEqual(len(path.name), 255)
        listed = self.cli("list").stdout.decode().splitlines()[1:]
        self.assertEqual({line.split()[0] for line in listed}, set(names))
        for name in names:
            self.cli("stop", name)
            self.cli("rm", name)
        self.cli("s", "A" * 129, "--", "/bin/sleep", "120", expect=2)

    def test_detached_argv_cwd_environment_and_stdio(self):
        arg = 'two words "quoted"\n中文\\path'
        code = (
            "import json,os,sys,time;"
            "print(json.dumps([sys.argv[1:],os.getcwd(),os.getenv('BGX_TEST_VALUE'),sys.stdin.read()]),flush=True);"
            "print('stderr-line',file=sys.stderr,flush=True);"
            "print('ready',flush=True);time.sleep(120)"
        )
        before = time.monotonic()
        self.cli("start", "web", "--", sys.executable, "-c", code, arg, "", "--force")
        self.assertLess(time.monotonic() - before, 5)
        record = self.track()
        output = self.wait_log(b"ready")
        argv, cwd, value, stdin = json.loads(output.splitlines()[0])
        self.assertEqual(argv, [arg, "", "--force"])
        self.assertEqual(Path(cwd).resolve(), self.cwd.resolve())
        self.assertEqual(value, "inherited value")
        self.assertEqual(stdin, "")
        self.assertIn(b"stderr-line", output)
        self.assertEqual(record["argv"][-3:], [arg, "", "--force"])
        self.assertNotIn("inherited value", (self.directory() / "meta.json").read_text())
        self.assertIn(b"running", self.cli("ls", cwd=self.base).stdout)
        self.cli("stop", "web", cwd=self.base)
        self.assertEqual(self.cli("log", "web").stdout, output)
        self.assertEqual(self.record()["process_identity"], record["process_identity"])
        self.assertEqual(self.record()["state"], "exited")
        self.cli("stop", "web")  # idempotent
        self.cli("rm", "web")
        self.assertFalse(self.directory().exists())
        self.assertTrue((self.state / "state.lock").exists())

    def test_active_duplicate_preserves_record_and_log(self):
        self.start()
        meta = (self.directory() / "meta.json").read_bytes()
        output = self.log_path().read_bytes()
        self.cli("start", "web", "--", "/bin/echo", "other", expect=1)
        self.assertEqual(meta, (self.directory() / "meta.json").read_bytes())
        self.assertEqual(output, self.log_path().read_bytes())
        self.cli("rm", "web", expect=1)

    def test_concurrent_name_claim(self):
        args = [str(BINARY), "start", "same", "--", "/bin/sleep", "120"]
        children = [subprocess.Popen(args, env=self.env, cwd=self.cwd,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(4)]
        results = []
        for child in children:
            out, err = child.communicate(timeout=10)
            results.append(child.returncode)
            self.assertNotIn(b"AddressSanitizer", err)
        self.track("same")
        self.assertEqual(sorted(results), [0, 1, 1, 1])
        self.cli("stop", "same")

    def test_exec_failures_retain_only_the_current_run(self):
        script = self.base / "not-executable"
        script.write_text("#!/bin/sh\nexit 0\n")
        for command in [str(self.base / "missing"), str(script)]:
            result = self.cli("start", "broken", "--", command, expect=1)
            self.assertEqual(result.stdout, b"")
            self.assertIn(b"bgx: broken:", result.stderr)
            record = self.record("broken")
            self.assertEqual(record["state"], "failed")
            self.assertNotIn("process_identity", record)
            self.assertEqual(record["argv"], [command])
            self.assertIn("execute", record["error"])
            self.assertEqual(self.cli("log", "broken").stdout, b"")
        self.cli("rm", "broken")

    def test_path_lookup_and_no_implicit_shell(self):
        script = self.cwd / "custom-command"
        script.write_text("#!/bin/sh\nprintf 'path-ok\\n'\n")
        script.chmod(0o700)
        env = self.env.copy()
        env["PATH"] = str(self.cwd)
        self.cli("start", "web", "--", "custom-command", env=env)
        self.track()
        self.wait_exited()
        self.assertEqual(self.cli("log", "web").stdout, b"path-ok\n")
        marker = self.cwd / "should-not-exist"
        script.write_text("touch should-not-exist\n")
        self.cli("rm", "web")
        self.cli("start", "web", "--", "custom-command", env=env, expect=1)
        self.assertFalse(marker.exists())
        self.assertEqual(self.record()["state"], "failed")

    def test_log_clear_preserves_running_task_and_open_log(self):
        gate = self.cwd / "continue"
        record = self.start(code=(
            "import os,time; from pathlib import Path\n"
            "os.write(1,b'ready\\n')\n"
            "while not Path('continue').exists(): time.sleep(0.01)\n"
            "os.write(2,b'next\\n'); time.sleep(120)\n"
        ))
        path = self.log_path()
        with path.open("rb") as log:
            child = self.follow()
            self.expect_output(child, b"ready\n")
            result = self.cli("log", "web", "--clear")
            self.assertEqual((result.stdout, result.stderr), (b"", b""))
            self.assertEqual(self.record(), record)
            self.assertEqual(os.fstat(log.fileno()).st_ino, path.stat().st_ino)
            self.assertEqual(log.read(), b"")
            gate.touch()
            self.expect_output(child, b"next\n")
            self.stop_follow(child)
        self.cli("stop", "web")
        self.assertEqual(self.cli("log", "web").stdout, b"next\n")

    def test_log_clear_waits_for_state_lock(self):
        import fcntl
        path = self.make_log(b"saved output\n")
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            child = self.spawn(["log", "--clear", "web"])
            self.wait_for_lock(child, lock)
            self.assertEqual(path.read_bytes(), b"saved output\n")
        out, err = child.communicate(timeout=5)
        self.assertEqual((child.returncode, out, err), (0, b"", b""))
        self.assertEqual(path.read_bytes(), b"")

    def test_log_clear_rechecks_identity_under_lock_and_keeps_diagnostics(self):
        import fcntl
        original = self.start()
        output = self.log_path().read_bytes()
        changed = deepcopy(original)
        changed["process_identity"]["start_marker"] += "-wrong"
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            child = self.spawn(["log", "web", "--clear"])
            self.wait_for_lock(child, lock)
            self.save(changed)
        out, err = child.communicate(timeout=5)
        self.assertEqual(self.cli("log", "web").stdout, output)
        self.assertEqual((child.returncode, out), (1, b""))
        self.assertIn(b"bgx: web:", err)
        self.assertIn(b"stale", err)
        self.assertEqual(self.record(), changed)
        self.save(original)
        self.cli("stop", "web")

    def test_log_clear_validates_arguments_and_files_before_truncating(self):
        log = self.make_log(b"saved output\n")
        for options in [("--clear", "--tail", "0"), ("-f", "--clear"), ("--clear", "--clear")]:
            self.cli("log", "web", *options, expect=2)
            self.assertEqual(log.read_bytes(), b"saved output\n")

        meta = self.directory() / "meta.json"
        saved = meta.read_bytes()
        meta.write_text("{broken")
        self.cli("log", "web", "--clear", expect=1)
        self.assertEqual(log.read_bytes(), b"saved output\n")
        meta.write_bytes(saved)

        outside = self.base / "linked output"
        outside.write_bytes(b"saved output\n")
        log.unlink()
        log.symlink_to(outside)
        self.cli("log", "web", "--clear", expect=1)
        self.assertEqual(outside.read_bytes(), b"saved output\n")
        log.unlink()
        self.cli("log", "web", "--clear", expect=1)
        self.assertFalse(log.exists())

    def test_log_missing_instance_does_not_create_state_or_locks(self):
        result = self.cli("log", "missing", expect=1)
        self.assertIn(b"bgx: missing: instance not found", result.stderr)
        self.assertFalse(self.state.exists())
        (self.state / "instances").mkdir(parents=True)
        result = self.cli("log", "missing", expect=1)
        self.assertIn(b"bgx: missing: instance not found", result.stderr)
        self.assertFalse((self.state / "state.lock").exists())
        self.assertEqual(list((self.state / "instances").iterdir()), [])

    def test_log_reads_readonly_state_with_or_without_lock(self):
        path = self.make_log(b"saved output\n")
        lock_file = self.state / "state.lock"
        directories = [self.state, self.state / "instances", self.directory()]
        files = [self.directory() / "meta.json", path]
        for remove_lock in [False, True]:
            if remove_lock:
                lock_file.unlink()
            try:
                if not remove_lock:
                    lock_file.chmod(0o400)
                for directory in directories:
                    directory.chmod(0o500)
                for file in files:
                    file.chmod(0o400)
                self.assertEqual(self.cli("log", "web").stdout, b"saved output\n")
                self.assertEqual(lock_file.exists(), not remove_lock)
                for directory in directories:
                    self.assertEqual(directory.stat().st_mode & 0o777, 0o500)
                for file in files:
                    self.assertEqual(file.stat().st_mode & 0o777, 0o400)
            finally:
                for directory in directories:
                    directory.chmod(0o700)
                for file in files:
                    file.chmod(0o600)
                if lock_file.exists():
                    lock_file.chmod(0o600)

    def test_log_shares_read_lock_and_waits_for_exclusive_writer(self):
        import fcntl
        path = self.make_log(b"saved output\n")
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            self.assertEqual(self.cli("log", "web").stdout, b"saved output\n")
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            reader = self.spawn(["log", "web"])
            self.wait_for_lock(reader, lock)
            path.write_bytes(b"updated output\n")
        out, err = reader.communicate(timeout=5)
        self.assertEqual((reader.returncode, out, err), (0, b"updated output\n", b""))

    def test_log_rejects_invalid_record(self):
        self.make_log(b"saved output\n")
        path = self.directory() / "meta.json"
        path.write_text("{broken")
        result = self.cli("log", "web", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"invalid JSON metadata", result.stderr)
        self.assertEqual(path.read_text(), "{broken")

    def test_log_is_full_raw_snapshot_and_missing_log_errors(self):
        output = b"line\n" * 500 + b"\x00raw\xffwithout-final-newline"
        path = self.make_log(output)
        self.assertEqual(self.cli("log", "web").stdout, output)
        path.unlink()
        self.cli("log", "web", expect=1)
        self.cli("log", "missing", expect=1)

    def test_log_tail_preserves_lines_and_raw_bytes(self):
        path = self.make_log()
        samples = [b"", b"\n", b"\n\n", b"one", b"one\n", b"one\ntwo",
                   b"one\ntwo\n", b"one\n\n", b"a\r\nb\x00\xff\r\n", "一\n二".encode()]
        for size in [32766, 32767, 32768, 32769, 65536]:
            samples.extend([b"prefix\n" + b"x" * size + b"\nlast\n",
                            b"prefix\n" + b"x" * size])
        for data in samples:
            path.write_bytes(data)
            lines = data.split(b"\n")
            if data.endswith(b"\n"):
                lines.pop()
            for count in [0, 1, 2, 10, 18446744073709551615]:
                with self.subTest(length=len(data), count=count):
                    expected = b"\n".join(lines[-count:]) if count else b""
                    if count and data.endswith(b"\n"):
                        expected += b"\n"
                    self.assertEqual(self.cli("log", "web", "--tail", str(count)).stdout, expected)
        self.assertEqual(self.cli("log", "--tail", "1", "web").stdout, b"x" * 65536)
        self.assertEqual(self.cli("log", "-n", "1", "web").stdout, b"x" * 65536)
        self.assertEqual(self.cli("log", "web", "-n", "0").stdout, b"")
        self.cli("log", "missing", "--tail", "0", expect=1)

    def test_log_tail_rejects_invalid_counts(self):
        for count in ["", "-1", "+1", "1.5", " 1", "1 ", "1x", "1_000", "9" * 100]:
            self.cli("log", "web", "--tail", count, expect=2)
            self.cli("log", "web", "-n", count, expect=2)
        for args in [("log", "web", "--tail"), ("log", "web", "-n"), ("log", "--tail", "1"),
                     ("log", "web", "--tail", "1", "--tail", "2"),
                     ("log", "web", "-n", "1", "--tail", "2"),
                     ("log", "web", "-n", "1", "--clear"),
                     ("log", "web", "-n", "1", "--path")]:
            self.cli(*args, expect=2)
        self.assertFalse(self.state.exists())

    def test_log_snapshots_survive_removal_and_ignore_appends(self):
        cases = [([], b"", b"a" * (2 * 1024 * 1024)),
                 (["--tail", "1"], b"skip\n", b"x" * (2 * 1024 * 1024) + b"\n")]
        for options, prefix, output in cases:
            with self.subTest(options=options):
                path = self.make_log(prefix + output)
                child = subprocess.Popen([str(BINARY), "log", "web", *options], env=self.env,
                                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
                try:
                    first = child.stdout.read(1)
                    self.assertEqual(first, output[:1])
                    with path.open("ab") as stream:
                        stream.write(b"new data\n")
                    self.cli("rm", "web")  # Must not wait for the slow stdout consumer.
                    rest, errors = child.communicate(timeout=5)
                    self.assertEqual(child.returncode, 0, errors)
                    self.assertEqual(first + rest, output)
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait()

    def test_log_follow_prints_history_then_appends_raw_bytes(self):
        marker = self.base / "append-now"
        code = (
            "import os,sys,time\n"
            "print('one',flush=True)\n"
            "sys.stdout.write('partial')\n"
            "sys.stdout.flush()\n"
            "while not os.path.exists(sys.argv[1]): time.sleep(0.01)\n"
            "sys.stdout.write('-two'+chr(10))\n"
            "sys.stdout.flush()\n"
            "time.sleep(120)\n"
        )
        self.cli("start", "web", "--", sys.executable, "-c", code, str(marker))
        record = self.track()
        child = self.follow()
        self.expect_output(child, b"one\npartial")
        self.expect_no_output(child)
        marker.write_text("go")
        self.expect_output(child, b"-two\n")
        self.expect_no_output(child)
        self.stop_follow(child)
        os.kill(record["process_identity"]["pid"], 0)
        self.assertIn(b"Status:        running", self.cli("info", "web").stdout)
        self.cli("stop", "web")

    def test_log_follow_tail_selection_and_zero_starts_at_end(self):
        path = self.make_log(b"a\nb\nc\n")
        child = self.follow("--tail", "1")
        self.expect_output(child, b"c\n")
        self.expect_no_output(child)
        with path.open("ab") as stream:
            stream.write(b"d\n")
        self.expect_output(child, b"d\n")
        self.stop_follow(child)
        child = self.follow("--tail", "0")
        self.expect_no_output(child)
        with path.open("ab") as stream:
            stream.write(b"new\n")
        self.expect_output(child, b"new\n")
        self.stop_follow(child)

    def test_log_follow_accepts_options_before_or_after_name(self):
        self.make_log(b"kept\n")
        for command in [["log", "-f", "web"],
                        ["log", "--tail", "1", "web", "-f"],
                        ["log", "web", "-f", "--tail", "1"],
                        ["log", "--follow", "web", "--tail", "1"]]:
            with self.subTest(command=command):
                child = self.spawn(command)
                self.expect_output(child, b"kept\n")
                self.expect_no_output(child)
                self.stop_follow(child)

    def test_log_follow_survives_unlink_with_live_writer(self):
        marker = self.base / "after-unlink"
        code = (
            "import os,sys,time\n"
            "print('ready',flush=True)\n"
            "while not os.path.exists(sys.argv[1]): time.sleep(0.01)\n"
            "print('after-unlink',flush=True)\n"
            "time.sleep(120)\n"
        )
        self.cli("start", "web", "--", sys.executable, "-c", code, str(marker))
        self.track()
        child = self.follow()
        self.expect_output(child, b"ready\n")
        (self.log_path()).unlink()
        marker.write_text("go")
        self.expect_output(child, b"after-unlink\n")
        self.stop_follow(child)
        self.cli("stop", "web")
        self.cli("rm", "web")

    def test_log_follow_keeps_original_file_when_task_is_replaced(self):
        marker = self.base / "exit-now"
        code = (
            "import os,sys,time\n"
            "print('alpha',flush=True)\n"
            "while not os.path.exists(sys.argv[1]): time.sleep(0.01)\n"
            "print('alpha2',flush=True)\n"
        )
        self.cli("start", "web", "--", sys.executable, "-c", code, str(marker))
        self.track()
        child = self.follow()
        self.expect_output(child, b"alpha\n")
        marker.write_text("go")
        self.expect_output(child, b"alpha2\n")
        self.wait_exited()
        self.cli("start", "web", "--", "/bin/echo", "beta")
        self.track()
        self.wait_log(b"beta")
        self.assertIsNone(child.poll())
        self.expect_no_output(child)
        self.stop_follow(child)
        self.wait_exited()
        self.cli("rm", "web")

    def test_log_follow_recovers_from_observed_truncation(self):
        path = self.make_log(b"first line\nsecond line\n")
        child = self.follow()
        self.expect_output(child, b"first line\nsecond line\n")
        self.expect_no_output(child)
        path.write_bytes(b"replacement\n")
        self.expect_output(child, b"replacement\n")
        self.expect_no_output(child)
        self.stop_follow(child)

    def test_log_follow_stays_after_task_exit_and_interrupt_ends_only_viewer(self):
        path = self.make_log(b"done\n")
        child = self.follow()
        self.expect_output(child, b"done\n")
        self.expect_no_output(child)
        self.assertIsNone(child.poll())
        self.assertIn(b"exited", self.cli("info", "web").stdout)
        with path.open("ab") as stream:
            stream.write(b"after exit\n")
        self.expect_output(child, b"after exit\n")
        self.expect_no_output(child)
        self.stop_follow(child)

    def test_log_follow_startup_errors_are_immediate_and_readonly(self):
        result = self.cli("log", "missing", "--follow", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"bgx: missing: instance not found", result.stderr)
        self.assertFalse(self.state.exists())
        path = self.make_log(b"data\n")
        meta = self.directory() / "meta.json"
        record = self.record()
        entries = sorted(entry.name for entry in self.state.iterdir())
        path.unlink()
        result = self.cli("log", "-f", "web", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"output.log", result.stderr)
        path.write_bytes(b"data\n")
        meta.write_text("{broken")
        result = self.cli("log", "web", "--follow", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"invalid JSON metadata", result.stderr)
        self.assertEqual(meta.read_text(), "{broken")
        self.save(record)
        if os.geteuid() != 0:
            path.chmod(0)
            try:
                result = self.cli("log", "web", "-f", expect=1)
                self.assertEqual(result.stdout, b"")
                self.assertIn(b"output.log", result.stderr)
            finally:
                path.chmod(0o600)
        self.assertEqual(sorted(entry.name for entry in self.state.iterdir()), entries)

    def test_log_follow_is_readonly_and_releases_state_lock(self):
        import fcntl
        path = self.make_log(b"saved output\n")
        meta = self.directory() / "meta.json"
        lock_file = self.state / "state.lock"
        with lock_file.open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            child = self.follow()
            self.expect_output(child, b"saved output\n")
            fcntl.flock(lock, fcntl.LOCK_UN)
            # log -f must have released state.lock before streaming/following.
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.flock(lock, fcntl.LOCK_UN)
            self.stop_follow(child)
        lock_file.unlink()
        before = meta.read_bytes()
        directories = [self.state, self.state / "instances", self.directory()]
        files = [meta, path]
        try:
            for directory in directories:
                directory.chmod(0o500)
            for file in files:
                file.chmod(0o400)
            child = self.follow()
            self.expect_output(child, b"saved output\n")
            self.expect_no_output(child)
            self.stop_follow(child)
            self.assertFalse(lock_file.exists())
            self.assertEqual(meta.read_bytes(), before)
            for directory in directories:
                self.assertEqual(directory.stat().st_mode & 0o777, 0o500)
            for file in files:
                self.assertEqual(file.stat().st_mode & 0o777, 0o400)
        finally:
            for directory in directories:
                directory.chmod(0o700)
            for file in files:
                file.chmod(0o600)

    def test_log_follow_pipe_closure_during_initial_history_exits_zero(self):
        self.make_log(b"x" * (4 * 1024 * 1024))
        child = self.follow()
        child.stdout.close()
        self.assertEqual(child.wait(timeout=10), 0)
        self.assertEqual(child.stderr.read(), b"")
        child.stderr.close()
        self.followers.remove(child)

    def test_log_follow_pipe_closure_on_later_write_exits_zero(self):
        path = self.make_log(b"start\n")
        child = self.follow()
        self.expect_output(child, b"start\n")
        self.expect_no_output(child)
        child.stdout.close()
        with path.open("ab") as stream:
            stream.write(b"later\n")
        self.assertEqual(child.wait(timeout=10), 0)
        self.assertEqual(child.stderr.read(), b"")
        child.stderr.close()
        self.followers.remove(child)

    def test_log_without_follow_pipe_closure_exits_zero(self):
        self.make_log(b"payload\n" * 1000000)
        child = self.spawn(["log", "web"])
        child.stdout.close()
        self.assertEqual(child.wait(timeout=10), 0)
        self.assertEqual(child.stderr.read(), b"")
        child.stderr.close()
        self.followers.remove(child)

    def test_readonly_commands_exit_zero_on_closed_pipe(self):
        def run_closed_pipe(command):
            r_fd, w_fd = os.pipe()
            os.close(r_fd)
            try:
                return subprocess.run(
                    [str(BINARY), *command], stdout=w_fd, stderr=subprocess.PIPE,
                    cwd=self.cwd, env=self.env, timeout=10,
                )
            finally:
                os.close(w_fd)

        for command in [["list"], ["list", "--json"], ["prune", "--dry-run"]]:
            with self.subTest(empty=command):
                res = run_closed_pipe(command)
                self.assertEqual(res.returncode, 0)
                self.assertEqual(res.stderr, b"")

        self.cli("start", "a-big", "--", "/bin/echo", "x" * 16384)
        self.track("a-big")
        self.cli("start", "z-small", "--", "/bin/echo", "ok")
        self.track("z-small")
        self.wait_exited("a-big")
        self.wait_exited("z-small")
        commands = [
            ["list"], ["list", "--json"], ["list", "-q"],
            ["info", "a-big"], ["info", "a-big", "--json"],
            ["log", "--path", "a-big"], ["prune", "--dry-run"],
        ]
        for command in commands:
            with self.subTest(command=command):
                res = run_closed_pipe(command)
                self.assertEqual(res.returncode, 0)
                self.assertEqual(res.stderr, b"")
        if os.path.exists("/dev/full"):
            for command in commands:
                with self.subTest(dev_full=command):
                    with open("/dev/full", "wb") as sink:
                        res = subprocess.run(
                            [str(BINARY), *command], stdout=sink, stderr=subprocess.PIPE,
                            cwd=self.cwd, env=self.env, timeout=15,
                        )
                    self.assertEqual(res.returncode, 1)
                    self.assertNotEqual(res.stderr, b"")
                    self.assertNotIn(b"AddressSanitizer", res.stderr)
                    self.assertNotIn(b"runtime error:", res.stderr)

        # A closed pipe mid-output must still report corrupt records loaded later.
        self.cli("stop", "z-small")
        template = self.record("z-small")
        pad_names = []
        for idx in range(160):
            name = f"a-{idx:03d}-" + ("p" * 100)
            rec = deepcopy(template)
            rec["run_id"] = f"{idx:032x}"
            pad_dir = self.directory(name)
            pad_dir.mkdir(mode=0o700)
            meta = pad_dir / "meta.json"
            meta.write_text(json.dumps(rec))
            meta.chmod(0o600)
            pad_names.append(name)
        broken_dir = self.directory("z-broken")
        broken_dir.mkdir(mode=0o700)
        broken_meta = broken_dir / "meta.json"
        broken_meta.write_text("{corrupt")
        broken_meta.chmod(0o600)
        for command in [["list"], ["list", "--json"], ["list", "-q"], ["prune", "--dry-run"]]:
            with self.subTest(corrupt_closed_pipe=command):
                res = run_closed_pipe(command)
                self.assertEqual(res.returncode, 1)
                self.assertIn(b"z-broken", res.stderr)
                self.assertNotIn(b"a-000-", res.stderr)
                self.assertNotIn(b"Broken pipe", res.stderr)
                self.assertNotIn(b"AddressSanitizer", res.stderr)
                self.assertNotIn(b"runtime error:", res.stderr)
        self.cli("rm", "--force", "z-broken")

        stale = self.start("z-stale")
        stale["process_identity"]["start_marker"] += "-wrong"
        self.save(stale, "z-stale")
        with self.subTest(stale_closed_pipe=["prune", "--dry-run"]):
            res = run_closed_pipe(["prune", "--dry-run"])
            self.assertEqual(res.returncode, 1)
            self.assertIn(b"z-stale", res.stderr)
            self.assertNotIn(b"Broken pipe", res.stderr)
            self.assertNotIn(b"AddressSanitizer", res.stderr)
            self.assertNotIn(b"runtime error:", res.stderr)
        self.cli("rm", "--force", "z-stale")
        self.cli("rm", "a-big", "z-small", *pad_names)

    def test_identity_mismatch_refuses_mutation(self):
        original = self.start()
        record = deepcopy(original)
        record["process_identity"]["start_marker"] += "-wrong"
        self.save(record)
        before = (self.directory() / "meta.json").read_bytes()
        for args in [("stop", "web"), ("rm", "web"), ("start", "web", "--", "/bin/true")]:
            self.cli(*args, expect=1)
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
        os.kill(original["process_identity"]["pid"], 0)
        self.cli("rm", "web", "--force")
        os.kill(original["process_identity"]["pid"], 0)

    def test_previous_boot_is_exited_and_never_signals_reused_pid(self):
        # Simulate an old record whose PID/PGID now refer to a live, unrelated
        # process. The boot mismatch must bypass all signaling of that process.
        for operation in ["stop", "rm", "start"]:
            with self.subTest(operation=operation):
                original = self.start()
                old = deepcopy(original)
                old["process_identity"]["boot_id"] = "previous-boot"
                self.save(old)
                row = self.cli("ls").stdout.decode().splitlines()[1].split()
                self.assertEqual(row[:5], ["web", "exited", "-", "-", "-"])
                if operation == "stop":
                    self.cli("stop", "web")
                    self.assertEqual(self.record()["process_identity"], old["process_identity"])
                    self.assertEqual(self.record()["state"], "exited")
                elif operation == "rm":
                    self.cli("rm", "web")
                    self.assertFalse(self.directory().exists())
                else:
                    self.start()
                    self.track()
                    self.wait_log(b"ready")
                    self.assertEqual(self.record()["state"], "started")
                os.kill(original["process_identity"]["pid"], 0)
                self.cli("rm", "web", "--force")

    def test_exited_group_leader_keeps_group_manageable(self):
        self.cli("start", "group", "--", "/bin/sh", "-c", "sleep 120 & echo ready $!")
        record = self.track("group")
        child = int(self.wait_log(b"ready", "group").split()[1])
        leader = record["process_identity"]["pid"]
        self.assertEqual(os.getsid(child), leader)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            state = subprocess.run(["ps", "-o", "stat=", "-p", str(leader)],
                                   capture_output=True, timeout=1).stdout.strip()
            if not state or state.startswith(b"Z"):
                break
            time.sleep(0.01)
        else:
            self.fail("group leader did not exit")

        rows = self.cli("list", "--running").stdout.decode().splitlines()
        self.assertEqual(rows[0].split()[:4], ["NAME", "STATUS", "PID", "PGID"])
        self.assertEqual(rows[1].split()[:4], ["group", "running", "-", str(leader)])
        self.assertIn(b"Leader:        exited", self.cli("info", "group").stdout)
        self.cli("stop", "group")
        state = subprocess.run(["ps", "-o", "stat=", "-p", str(child)],
                               capture_output=True, timeout=1).stdout.strip()
        self.assertTrue(not state or state.startswith(b"Z"), state)
        self.cli("rm", "group")

    def test_leaderless_group_from_another_session_is_stale(self):
        self.cli("start", "old", "--", TRUE)
        self.wait_exited("old")
        # Simulate reuse of the old group number inside an unrelated session.
        with subprocess.Popen(["/bin/sh", "-c", "sleep 120 >/dev/null 2>&1 & echo $!"],
                              preexec_fn=os.setpgrp, stdout=subprocess.PIPE) as wrapper:
            self.groups.add(wrapper.pid)
            child = int(wrapper.communicate(timeout=3)[0])
        self.assertEqual(os.getpgid(child), wrapper.pid)
        self.assertNotEqual(os.getsid(child), wrapper.pid)
        old = self.record("old")
        old["process_identity"].update(pid=wrapper.pid, process_group=wrapper.pid)
        self.save(old, "old")
        self.assertIn(b"stale", self.cli("info", "old").stdout)
        self.cli("stop", "old", expect=1)
        self.cli("restart", "old", expect=1)
        os.kill(child, 0)

    def test_reused_pid_outside_vanished_group_does_not_block_reuse(self):
        self.cli("start", "old", "--", TRUE)
        self.wait_exited("old")
        old = self.record("old")
        with subprocess.Popen(["/bin/sleep", "120"]) as unrelated:
            try:
                self.assertNotEqual(os.getpgid(unrelated.pid), unrelated.pid)
                old["process_identity"].update(pid=unrelated.pid, process_group=unrelated.pid)
                self.save(old, "old")
                self.assertIn(b"exited", self.cli("info", "old").stdout)
                self.cli("start", "old", "--", TRUE)
                self.assertIsNone(unrelated.poll())
            finally:
                unrelated.terminate()

    def test_uptime_shows_days_and_hours_minutes_seconds(self):
        original = self.start()
        for elapsed in [0, 59, 60, 3599, 3600, 86399, 86400,
                        3 * 86400 + 4 * 3600 + 5 * 60 + 6,
                        21 * 86400, 1000 * 86400 + 125, -3600]:
            with self.subTest(elapsed=elapsed):
                started = int(time.time()) - elapsed
                record = deepcopy(original)
                record["started_at"] = datetime.fromtimestamp(started, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                self.save(record)
                for command in [("ls",), ("info", "web")]:
                    before = int(time.time())
                    lines = self.cli(*command).stdout.decode().splitlines()
                    after = int(time.time())
                    if command == ("ls",):
                        column = lines[0].index("UPTIME")
                        end = lines[0].index("COMMAND")
                        uptime = lines[1][column:end].strip()
                        self.assertTrue(lines[1][end:].startswith(sys.executable))
                    else:
                        uptime = next(line.split(":", 1)[1].strip()
                                      for line in lines if line.startswith("Uptime:"))
                    self.assertRegex(uptime, r"^(?:[1-9]\d*d )?\d{2}:\d{2}:\d{2}$")
                    days, clock = uptime.split(" ") if " " in uptime else ("0d", uptime)
                    h, m, s = map(int, clock.split(":"))
                    self.assertLess(h, 24)
                    self.assertLess(m, 60)
                    self.assertLess(s, 60)
                    seconds = int(days[:-1]) * 86400 + h * 3600 + m * 60 + s
                    self.assertGreaterEqual(seconds, max(0, before - started))
                    self.assertLessEqual(seconds, max(0, after - started))
        self.save(original)
        self.cli("stop", "web")
        self.assertEqual(self.cli("ls").stdout.decode().splitlines()[1].split()[4], "-")
        self.assertIn("Uptime:        -", self.cli("info", "web").stdout.decode())

    def test_force_remove_does_not_stop_target_and_reuse_is_independent(self):
        original = self.start()
        (self.directory() / "meta.json").write_text("broken")
        self.cli("rm", "web", expect=1)
        result = self.cli("rm", "web", "--force")
        self.assertIn(b"no processes will be stopped", result.stderr)
        self.assertFalse(self.directory().exists())
        os.kill(original["process_identity"]["pid"], 0)
        self.start()
        self.cli("stop", "web")
        os.kill(original["process_identity"]["pid"], 0)
        self.cli("rm", "--force", "missing")

    def test_prune_removes_only_exited_tasks(self):
        self.start("live")
        self.cli("start", "done", "--", "/bin/echo", "done")
        self.track("done")
        self.wait_exited("done")
        self.start("stopped")
        self.cli("stop", "stopped")
        live = (self.directory("live") / "meta.json").read_bytes()
        result = self.cli("prune")
        self.assertEqual(result.stdout, b"Removed done\nRemoved stopped\nRemoved 2 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertFalse(self.directory("done").exists())
        self.assertFalse(self.directory("stopped").exists())
        self.assertEqual((self.directory("live") / "meta.json").read_bytes(), live)
        self.assertIn(b"running", self.cli("ls").stdout)
        # state.lock coordinates commands; pruning retains it.
        self.assertTrue((self.state / "state.lock").exists())
        self.cli("stop", "live")
        result = self.cli("prune")
        self.assertEqual(result.stdout, b"Removed live\nRemoved 1 task(s).\n")
        self.assertFalse(self.directory("live").exists())

    def test_prune_dry_run_previews_without_mutation_or_creating_lock(self):
        import fcntl
        self.start("live")
        self.start("stopped")
        self.cli("stop", "stopped")

        def snapshot():
            entries = {}
            for path in self.state.rglob("*"):
                entry = [path.stat().st_mode & 0o777, None]
                if path.is_file():
                    entry[1] = path.read_bytes()
                entries[str(path.relative_to(self.state))] = entry
            return entries

        before = snapshot()
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            result = self.cli("prune", "--dry-run")
        self.assertEqual(result.stdout, b"Would remove stopped\nWould remove 1 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertEqual(snapshot(), before)
        # A preview works without state.lock and never creates one.
        (self.state / "state.lock").unlink()
        before = snapshot()
        result = self.cli("prune", "--dry-run")
        self.assertEqual(result.stdout, b"Would remove stopped\nWould remove 1 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertFalse((self.state / "state.lock").exists())
        self.assertEqual(snapshot(), before)

    def test_prune_absent_and_empty_state_succeed_without_creation(self):
        absent = self.base / "absent"
        env = dict(self.env, BGX_STATE_HOME=str(absent))
        for args, expected in [(('prune',), b"Removed 0 task(s).\n"),
                               (('prune', '--dry-run'), b"Would remove 0 task(s).\n")]:
            with self.subTest(args=args):
                result = self.cli(*args, env=env)
                self.assertEqual(result.stdout, expected)
                self.assertEqual(result.stderr, b"")
                self.assertFalse(absent.exists())
        (absent / "instances").mkdir(parents=True)
        result = self.cli("prune", env=env)
        self.assertEqual(result.stdout, b"Removed 0 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertFalse((absent / "state.lock").exists())
        self.assertEqual(list((absent / "instances").iterdir()), [])

    def test_prune_creates_missing_state_lock(self):
        self.start("web")
        self.cli("stop", "web")
        (self.state / "state.lock").unlink()
        result = self.cli("prune")
        self.assertEqual(result.stdout, b"Removed web\nRemoved 1 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertFalse(self.directory().exists())
        self.assertEqual((self.state / "state.lock").stat().st_mode & 0o777, 0o600)

    def test_prune_reports_damaged_and_stale_records_and_continues(self):
        self.cli("start", "aaa", "--", "/bin/echo", "ok")
        self.track("aaa")
        self.wait_exited("aaa")
        self.cli("start", "bbb", "--", "/bin/echo", "ok")
        self.track("bbb")
        self.wait_exited("bbb")
        (self.directory("bbb") / "meta.json").write_text("{broken")
        stale = self.start("ccc")
        wrong = deepcopy(stale)
        wrong["process_identity"]["start_marker"] += "-wrong"
        self.save(wrong, "ccc")
        self.start("eee")
        self.cli("stop", "eee")
        records = {name: (self.directory(name) / "meta.json").read_bytes()
                   for name in ["bbb", "ccc"]}
        result = self.cli("prune", "--dry-run", expect=1)
        self.assertEqual(result.stdout, b"Would remove aaa\nWould remove eee\nWould remove 2 task(s).\n")
        self.assertIn(b"bgx: bbb: invalid JSON metadata", result.stderr)
        self.assertIn(b"bgx: ccc: process start marker does not match recorded identity", result.stderr)
        for name, contents in records.items():
            self.assertEqual((self.directory(name) / "meta.json").read_bytes(), contents, name)
        result = self.cli("prune", expect=1)
        self.assertEqual(result.stdout, b"Removed aaa\nRemoved eee\nRemoved 2 task(s).\n")
        self.assertIn(b"bgx: some tasks could not be pruned", result.stderr)
        self.assertFalse(self.directory("aaa").exists())
        self.assertFalse(self.directory("eee").exists())
        for name, contents in records.items():
            self.assertEqual((self.directory(name) / "meta.json").read_bytes(), contents, name)
        os.kill(stale["process_identity"]["pid"], 0)

    def test_prune_removes_failed_runs(self):
        self.start()
        self.cli("stop", "web")
        self.cli("start", "web", "--", str(self.base / "missing"), expect=1)
        self.assertEqual(self.record()["state"], "failed")
        result = self.cli("prune")
        self.assertEqual(result.stdout, b"Removed web\nRemoved 1 task(s).\n")
        self.assertFalse(self.directory().exists())

    def test_prune_sweeps_leftover_tmp_directories(self):
        self.start("live")
        orphan = self.state / "instances" / ".tmp-999999-0"
        orphan.mkdir()
        (orphan / "output.log").write_bytes(b"leftover\n")
        listed = self.cli("list")
        self.assertEqual(listed.stderr, b"")
        self.assertNotIn(b".tmp-", listed.stdout)
        preview = self.cli("prune", "--dry-run")
        self.assertEqual((preview.stdout, preview.stderr), (b"Would remove 0 task(s).\n", b""))
        self.assertTrue(orphan.exists())
        pruned = self.cli("prune")
        self.assertEqual((pruned.stdout, pruned.stderr), (b"Removed 0 task(s).\n", b""))
        self.assertFalse(orphan.exists())
        self.assertIn(b"running", self.cli("info", "live").stdout)
        self.cli("stop", "live")
        self.cli("rm", "live")

    @unittest.skipIf(os.geteuid() == 0, "requires a non-root user")
    def test_prune_continues_after_deletion_failure(self):
        for name in ["aaa", "bbb"]:
            self.start(name)
            self.cli("stop", name)
        blocked = self.directory("aaa")
        blocked.chmod(0o500)
        try:
            result = self.cli("prune", expect=1)
            self.assertEqual(result.stdout, b"Removed bbb\nRemoved 1 task(s).\n")
            self.assertIn(b"bgx: aaa:", result.stderr)
            self.assertIn(b"bgx: some tasks could not be pruned", result.stderr)
            self.assertTrue((blocked / "meta.json").exists())
            self.assertFalse(self.directory("bbb").exists())
        finally:
            blocked.chmod(0o700)
        result = self.cli("prune")
        self.assertEqual(result.stdout, b"Removed aaa\nRemoved 1 task(s).\n")
        self.assertFalse(blocked.exists())

    def test_prune_rejects_invalid_state_lock(self):
        for name in ["aaa", "bbb"]:
            self.start(name)
            self.cli("stop", name)
        lock = self.state / "state.lock"
        lock.unlink()
        lock.symlink_to(self.base / "elsewhere")
        result = self.cli("prune", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"open state lock", result.stderr)
        self.assertTrue(self.directory("aaa").exists())
        self.assertTrue(self.directory("bbb").exists())
        self.assertTrue(lock.is_symlink())

    @unittest.skipIf(os.geteuid() == 0, "requires a non-root user")
    def test_prune_reports_unreadable_record_and_continues(self):
        for name in ["aaa", "bbb"]:
            self.start(name)
            self.cli("stop", name)
        meta = self.directory("aaa") / "meta.json"
        meta.chmod(0)
        try:
            result = self.cli("prune", expect=1)
            self.assertEqual(result.stdout, b"Removed bbb\nRemoved 1 task(s).\n")
            self.assertIn(b"bgx: aaa:", result.stderr)
            self.assertIn(b"bgx: some tasks could not be pruned", result.stderr)
            self.assertTrue(self.directory("aaa").exists())
            self.assertFalse(self.directory("bbb").exists())
        finally:
            meta.chmod(0o600)

    def test_prune_fails_safely_when_names_cannot_be_enumerated(self):
        self.start("web")
        self.cli("stop", "web")
        (self.state / "instances" / "bad~name").mkdir()
        before = (self.directory() / "meta.json").read_bytes()
        result = self.cli("prune", expect=1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"bad~name", result.stderr)
        self.assertIn(b"name must use ASCII", result.stderr)
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)

    def test_prune_uses_configured_state_root(self):
        env = self.env.copy()
        env.pop("BGX_STATE_HOME")
        env["XDG_STATE_HOME"] = str(self.base / "xdg")
        self.cli("start", "quick", "--", "/bin/echo", "ok", env=env)
        self.cli("stop", "quick", env=env)
        result = self.cli("prune", env=env)
        self.assertEqual(result.stdout, b"Removed quick\nRemoved 1 task(s).\n")
        self.assertEqual(result.stderr, b"")
        self.assertFalse((self.base / "xdg" / "bgx" / "instances" / "quick").exists())
        self.assertFalse(self.state.exists())

    @unittest.skipUnless(os.path.exists("/dev/full"), "requires /dev/full")
    def test_prune_output_errors_do_not_claim_success(self):
        self.start()
        self.cli("stop", "web")
        with open("/dev/full", "wb") as sink:
            result = subprocess.run([str(BINARY), "prune"], stdout=sink, stderr=subprocess.PIPE,
                                    cwd=self.cwd, env=self.env, timeout=15)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"write output", result.stderr)
        self.assertNotIn(b"AddressSanitizer", result.stderr)
        self.assertNotIn(b"runtime error:", result.stderr)

    def test_state_lock_serializes_writers_and_allows_shared_readers(self):
        import fcntl
        self.start("web")
        with (self.state / "state.lock").open("rb") as lock:
            # Shared lock permits concurrent readers while blocking writers.
            fcntl.flock(lock, fcntl.LOCK_SH)
            self.assertIn(b"running", self.cli("list").stdout)
            self.assertIn(b"running", self.cli("info", "web").stdout)
            self.assertEqual(self.cli("log", "web").stdout, b"ready\n")
            self.assertEqual(self.cli("prune", "--dry-run").stdout, b"Would remove 0 task(s).\n")
            writer = self.spawn(["stop", "web"])
            self.wait_for_lock(writer, lock)
        out, err = writer.communicate(timeout=5)
        self.assertEqual((writer.returncode, out, err), (0, b"", b""))
        self.assertEqual(self.record("web")["state"], "exited")

        # Exclusive lock blocks both readers and writers until released.
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            reader = self.spawn(["list"])
            pruner = self.spawn(["prune"])
            self.wait_for_lock(reader, lock)
            self.wait_for_lock(pruner, lock)
        for child in [reader, pruner]:
            out, err = child.communicate(timeout=5)
            self.assertEqual((child.returncode, err), (0, b""), (out, err))
        self.assertFalse(self.directory("web").exists())

    def test_concurrent_stop_restart_and_prune_serialize_cleanly(self):
        import fcntl
        self.start("web")
        with (self.state / "state.lock").open("rb") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            pruner = self.spawn(["prune"])
            restarter = self.spawn(["restart", "web"])
            self.wait_for_lock(pruner, lock)
            self.wait_for_lock(restarter, lock)
        p_out, p_err = pruner.communicate(timeout=10)
        r_out, r_err = restarter.communicate(timeout=10)
        self.assertEqual((pruner.returncode, p_err), (0, b""), (p_out, p_err))
        self.assertEqual((restarter.returncode, r_out, r_err), (0, b"web\n", b""))
        self.track("web")
        self.assertIn(b"running", self.cli("info", "web").stdout)
        self.cli("stop", "web")
        self.cli("rm", "web")

    def test_instant_exit_and_signal_crash_record_cleanly(self):
        cases = [
            ("exit0", ["/bin/sh", "-c", "exit 0"]),
            ("exit1", ["/bin/sh", "-c", "exit 1"]),
            ("exit127", ["/bin/sh", "-c", "exit 127"]),
            ("abort", ["/bin/sh", "-c", "kill -ABRT $$"]),
        ]
        for name, cmd in cases:
            with self.subTest(name=name):
                result = self.cli("start", name, "--", *cmd)
                self.assertEqual((result.stdout, result.stderr), (f"{name}\n".encode(), b""))
                self.track(name)
                self.wait_exited(name)
                info = self.cli("info", name).stdout
                self.assertIn(b"Status:        exited", info)
                self.assertIn(b"Launch:        started", info)
        pruned = self.cli("prune")
        self.assertEqual(pruned.stderr, b"")
        self.assertIn(b"Removed 4 task(s).\n", pruned.stdout)

    def test_empty_start_marker_manages_descendants_and_rejects_reused_leader_pid(self):
        self.cli("start", "group", "--", "/bin/sh", "-c", "sleep 120 & echo ready $!")
        record = self.track("group")
        child = int(self.wait_log(b"ready", "group").split()[1])
        leader = record["process_identity"]["pid"]
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            state = subprocess.run(["ps", "-o", "stat=", "-p", str(leader)],
                                   capture_output=True, timeout=1).stdout.strip()
            if not state or state.startswith(b"Z"):
                break
            time.sleep(0.01)
        else:
            self.fail("group leader did not exit")
        # Simulate a wrapper that exited before process_start read its birth marker.
        leaderless = deepcopy(record)
        leaderless["process_identity"]["start_marker"] = ""
        self.save(leaderless, "group")
        rows = self.cli("list", "--running").stdout.decode().splitlines()
        self.assertEqual(rows[1].split()[:4], ["group", "running", "-", str(leader)])
        self.assertIn(b"Leader:        exited", self.cli("info", "group").stdout)
        self.cli("stop", "group")
        state = subprocess.run(["ps", "-o", "stat=", "-p", str(child)],
                               capture_output=True, timeout=1).stdout.strip()
        self.assertTrue(not state or state.startswith(b"Z"), state)
        self.cli("rm", "group")

        # If a live process occupies the recorded leader PID with an empty start_marker,
        # bgx must refuse to treat it as the original exited leader.
        live = self.start("live")
        tampered = deepcopy(live)
        tampered["process_identity"]["start_marker"] = ""
        self.save(tampered, "live")
        self.assertIn(b"Status:        stale", self.cli("info", "live").stdout)
        self.cli("stop", "live", expect=1)
        self.save(live, "live")
        self.cli("stop", "live")
        self.cli("rm", "live")

    def test_record_limit_includes_final_newline(self):
        self.cli("start", "web", "--", TRUE)
        self.track()
        self.wait_exited()
        self.cli("stop", "web")
        stopped = self.record()
        path = self.directory() / "meta.json"
        limit = 8 * 1024 * 1024
        padding = limit - path.stat().st_size
        for extra in (0, 1):
            with self.subTest(extra=extra):
                # The compact input fits. Saving the completion transition expands
                # it to exactly the file limit or one byte beyond it.
                record = dict(stopped, state="started", argv=[TRUE + "x" * (padding + extra)])
                path.write_text(json.dumps(record, separators=(",", ":"), ensure_ascii=False))
                self.assertLess(path.stat().st_size, limit)
                result = self.cli("stop", "web", expect=extra)
                if extra:
                    self.assertIn(b"record exceeds size limit", result.stderr)
                    self.assertEqual(self.record(), record)
                else:
                    self.assertEqual(path.stat().st_size, limit)
                self.assertIn(b"Would remove web", self.cli("prune", "--dry-run").stdout)

    @unittest.skipUnless(sys.platform == "darwin", "macOS boot session UUID")
    def test_darwin_boot_id_uses_boot_session_uuid(self):
        expected = subprocess.check_output(["sysctl", "-n", "kern.bootsessionuuid"]).decode().strip()
        record = self.start()
        self.assertEqual(record["process_identity"]["boot_id"], expected)
        self.cli("stop", "web")
        self.cli("rm", "web")

    def test_start_closes_high_inherited_file_descriptor(self):
        import resource
        import select
        soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
        target_fd = min(200, soft - 10)
        self.assertGreater(target_fd, 20)
        read_fd, write_fd = os.pipe()
        try:
            os.dup2(write_fd, target_fd)
            os.close(write_fd)
            write_fd = -1
            os.set_inheritable(target_fd, True)
            result = subprocess.run([str(BINARY), "start", "web", "--", "/bin/sleep", "120"],
                                    cwd=self.cwd, env=self.env, pass_fds=(target_fd,),
                                    capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.track()
            os.close(target_fd)
            target_fd = -1
            # Fail promptly if the detached child kept target_fd open.
            readable, _, _ = select.select([read_fd], [], [], 2.0)
            self.assertTrue(readable, "inherited descriptor remained open in child")
            self.assertEqual(os.read(read_fd, 1), b"")
        finally:
            for fd in (read_fd, write_fd, target_fd):
                if fd >= 0:
                    os.close(fd)
        self.cli("stop", "web")
        self.cli("rm", "web")

    def test_invalid_metadata_is_never_reset(self):
        original = self.start()
        path = self.directory() / "meta.json"
        base = json.dumps(original)
        variants = [
            base + "{}",
            base.replace('"schema_version": 5', '"schema_version": 4'),
            base.replace('"schema_version": 5', '"schema_version": 1e300'),
            base.replace('"schema_version": 5', '"schema_version": 5, "schema_version": 5'),
            base[:-1] + ', "name": "web"}',
            base.replace('"state": "started"', '"state": "started\\u0000suffix"'),
            base[:-1] + ', "surprise": true}',
        ]
        for text in variants:
            with self.subTest(text=text):
                path.write_text(text)
                self.cli("stop", "web", expect=1)
                self.cli("start", "web", "--", "/bin/echo", "new", expect=1)
                self.assertEqual(path.read_text(), text)
        self.save(original)
        self.cli("stop", "web")

    def test_permissions_and_readonly_inspection(self):
        self.start()
        path = self.directory() / "meta.json"
        before = path.read_bytes()
        self.cli("ls")
        self.assertEqual(before, path.read_bytes())
        for directory in [self.state, self.state / "instances", self.directory()]:
            self.assertEqual(directory.stat().st_mode & 0o777, 0o700)
        for file in [path, self.log_path(), self.state / "state.lock"]:
            self.assertEqual(file.stat().st_mode & 0o777, 0o600)

    def test_symlinks_are_not_followed(self):
        self.make_log()
        outside = self.base / "evidence"
        outside.write_text("keep")
        meta = self.directory() / "meta.json"
        meta.unlink()
        meta.symlink_to(outside)
        self.cli("start", "web", "--", "/bin/echo", "new", expect=1)
        self.cli("rm", "web", "--force")
        self.assertEqual(outside.read_text(), "keep")
        self.directory().symlink_to(self.cwd, target_is_directory=True)
        self.cli("start", "web", "--", "/bin/echo", "new", expect=1)
        self.cli("rm", "web", "--force")
        self.assertTrue(self.cwd.exists())

    def test_stop_escalates_and_kills_descendant_after_root_exit(self):
        code = (
            "import os,signal,time;"
            "pid=os.fork();"
            "signal.signal(signal.SIGTERM,signal.SIG_IGN) if pid==0 else None;"
            "print('ready-child' if pid==0 else 'ready-root',flush=True);"
            "time.sleep(120)"
        )
        self.start(code=code)
        self.wait_log(b"ready-child")
        before = time.monotonic()
        self.cli("stop", "web")
        elapsed = time.monotonic() - before
        self.assertGreaterEqual(elapsed, 4.8)
        self.assertLess(elapsed, 9)
        self.assertIn(b"exited", self.cli("ls").stdout)

    def test_state_root_precedence(self):
        env = self.env.copy()
        env.pop("BGX_STATE_HOME")
        env["HOME"] = str(self.base / "home")
        env["XDG_STATE_HOME"] = str(self.base / "xdg")
        self.cli("start", "quick", "--", "/bin/echo", "ok", env=env)
        self.assertTrue((self.base / "xdg" / "bgx" / "instances" / "quick" / "meta.json").exists())
        env["XDG_STATE_HOME"] = "relative-xdg"
        self.cli("start", "rel", "--", "/bin/echo", "ok", env=env)
        self.assertFalse((self.cwd / "relative-xdg").exists())
        self.assertTrue((self.base / "home" / ".local/state/bgx/instances/rel/meta.json").exists())
        env.pop("XDG_STATE_HOME")
        self.cli("start", "quick", "--", "/bin/echo", "ok", env=env)
        self.assertTrue((self.base / "home" / ".local/state/bgx/instances/quick/meta.json").exists())

    def test_info_shows_log_size_and_handles_missing_or_symlink_log(self):
        path = self.make_log(b"")
        cases = [
            (b"", "0 B"),
            (b"hello\n", "6 B"),
            (b"x" * 1023, "1023 B"),
            (b"x" * 1024, "1.0 KiB"),
            (b"x" * 1536, "1.5 KiB"),
            (b"x" * (1024 * 1024), "1.0 MiB"),
        ]
        for payload, expected in cases:
            with self.subTest(expected=expected):
                path.write_bytes(payload)
                fields = {key: value.strip() for key, value in
                          (line.split(":", 1) for line in self.cli("info", "web").stdout.decode().splitlines())}
                self.assertEqual(fields["Log size"], expected)
        outside = self.base / "target.log"
        outside.write_bytes(b"outside")
        path.unlink()
        fields = {key: value.strip() for key, value in
                  (line.split(":", 1) for line in self.cli("info", "web").stdout.decode().splitlines())}
        self.assertEqual(fields["Log size"], "-")
        path.symlink_to(outside)
        fields = {key: value.strip() for key, value in
                  (line.split(":", 1) for line in self.cli("info", "web").stdout.decode().splitlines())}
        self.assertEqual(fields["Log size"], "-")

    def test_list_colors_status_only_on_tty_and_respects_no_color(self):
        import re
        self.start("live")
        self.start("done")
        self.cli("stop", "done")
        stale = self.start("stale")
        changed = deepcopy(stale)
        changed["process_identity"]["start_marker"] += "-wrong"
        self.save(changed, "stale")

        def normalize_uptime(output):
            return re.sub(rb"\b\d{2}:\d{2}:\d{2}\b", b"00:00:00", output)

        plain = self.cli("list").stdout
        self.assertNotIn(b"\x1b[", plain)
        colored = self.run_pty("list", extra_env={"TERM": "xterm-256color"})
        self.assertIn(b"\x1b[32mrunning  \x1b[0m", colored)
        self.assertIn(b"\x1b[2mexited   \x1b[0m", colored)
        self.assertIn(b"\x1b[31mstale    \x1b[0m", colored)
        self.assertEqual(normalize_uptime(re.sub(rb"\x1b\[[0-9;]*m", b"", colored)),
                         normalize_uptime(plain))
        no_color = self.run_pty("list", extra_env={"TERM": "xterm-256color", "NO_COLOR": "1"})
        self.assertNotIn(b"\x1b[", no_color)
        self.assertEqual(normalize_uptime(no_color), normalize_uptime(plain))
        dumb = self.run_pty("list", extra_env={"TERM": "dumb"})
        self.assertNotIn(b"\x1b[", dumb)
        self.assertEqual(normalize_uptime(dumb), normalize_uptime(plain))

        # info highlights Status consistently on TTY and disables color on pipes / NO_COLOR / dumb.
        for name, expected_ansi in [("live", b"\x1b[32mrunning\x1b[0m"),
                                    ("done", b"\x1b[2mexited\x1b[0m"),
                                    ("stale", b"\x1b[31mstale\x1b[0m")]:
            info_plain = self.cli("info", name).stdout
            self.assertNotIn(b"\x1b[", info_plain)
            info_tty = self.run_pty("info", name, extra_env={"TERM": "xterm-256color"})
            self.assertIn(expected_ansi, info_tty)
            self.assertEqual(normalize_uptime(re.sub(rb"\x1b\[[0-9;]*m", b"", info_tty)),
                             normalize_uptime(info_plain))
            info_no_color = self.run_pty("info", name, extra_env={"TERM": "xterm-256color", "NO_COLOR": "1"})
            self.assertNotIn(b"\x1b[", info_no_color)
            self.assertEqual(normalize_uptime(info_no_color), normalize_uptime(info_plain))
            info_dumb = self.run_pty("info", name, extra_env={"TERM": "dumb"})
            self.assertNotIn(b"\x1b[", info_dumb)
            self.assertEqual(normalize_uptime(info_dumb), normalize_uptime(info_plain))

        self.save(stale, "stale")
        self.cli("stop", "live", "stale")

    def test_list_truncates_long_command_to_tty_width_only(self):
        import re
        long_ascii = "a" * 80
        long_cjk = "中文测试数据示例说明文字"
        emoji_arg = "✅✅"
        combining_fit = "e\u0301x"
        combining_cut = "e\u0301xxxx"
        long_name = "n" * 33  # Prefix is 33 + 44 = 77 cols, leaving exactly 3 cols in 80-col TTY.
        tasks = [
            ("ascii", long_ascii),
            ("short", "ok"),
            ("utf8", long_cjk),
            ("emoji", emoji_arg),
            ("comb", combining_fit),
            ("combcut", combining_cut),
            (long_name, long_ascii),
        ]
        for name, arg in tasks:
            self.cli("start", name, "--", "/bin/echo", arg)
            self.track(name)
            self.wait_exited(name)

        tty_env = {"TERM": "xterm-256color", "NO_COLOR": "1"}

        def list_pty(cols):
            return self.run_pty("list", cols=cols, extra_env=tty_env).decode("utf-8")

        # Piped output remains untruncated.
        piped = self.cli("list").stdout.decode("utf-8")
        for needle in (long_ascii, long_cjk, emoji_arg, combining_fit, combining_cut):
            self.assertIn(needle, piped)
        self.assertNotIn("...", piped)

        # 80-col TTY: prefix is 68 cols, leaving 12 cols for COMMAND (9 + "...").
        rows80 = {line.split()[0]: line for line in list_pty(80).splitlines()[1:]}
        self.assertEqual(len(rows80["ascii"]), 80)
        self.assertTrue(rows80["ascii"].endswith("/bin/echo..."))
        self.assertTrue(rows80["short"].endswith("/bin/echo ok"))
        self.assertNotIn("...", rows80["short"])
        # Emoji (✅ is width 2): "/bin/echo ✅✅" is 14 cols > 12 -> truncated cleanly to 80 cols.
        self.assertEqual(len(rows80["emoji"]), 80)
        self.assertTrue(rows80["emoji"].endswith("/bin/echo..."))
        # Combining accent (U+0301 is width 0): "/bin/echo e\u0301x" is 12 cols -> fits untruncated.
        self.assertTrue(rows80["comb"].endswith(f"/bin/echo {combining_fit}"))
        self.assertNotIn("...", rows80["comb"])
        # 33-char name leaves exactly 3 cols -> outputs "..." instead of overflowing.
        self.assertEqual(len(rows80[long_name]), 80)
        self.assertTrue(rows80[long_name].endswith(" ..."))

        # 82-col TTY (14 cols for COMMAND, 11 + "..."): preserves combining mark attached to 'e'.
        rows82 = {line.split()[0]: line for line in list_pty(82).splitlines()[1:]}
        self.assertTrue(rows82["combcut"].endswith("/bin/echo e\u0301..."))
        self.assertTrue(rows82["emoji"].endswith(f"/bin/echo {emoji_arg}"))
        self.assertNotIn("...", rows82["emoji"])

        # 83-col TTY (15 cols for COMMAND, 12 + "..."): includes first wide CJK / Emoji char.
        rows83 = {line.split()[0]: line for line in list_pty(83).splitlines()[1:]}
        self.assertTrue(rows83["utf8"].endswith("/bin/echo 中..."))

        # Narrow TTY keeps list --json and info completely untruncated.
        json_out = json.loads(self.run_pty("list", "--json", cols=80, extra_env=tty_env).decode("utf-8"))
        by_name = {item["name"]: item for item in json_out}
        self.assertEqual(by_name["ascii"]["argv"], ["/bin/echo", long_ascii])
        self.assertEqual(by_name["utf8"]["argv"], ["/bin/echo", long_cjk])
        info_out = self.run_pty("info", "ascii", cols=80, extra_env=tty_env).decode("utf-8")
        self.assertIn(long_ascii, info_out)

        # Wide TTY (200 cols) does not truncate.
        wide = list_pty(200)
        self.assertIn(long_ascii, wide)
        self.assertIn(long_cjk, wide)
        self.assertNotIn("...", wide)

        # Ultra-narrow TTY (50 cols, narrower than fixed columns + 3) falls back to untruncated.
        narrow = list_pty(50)
        self.assertIn(long_ascii, narrow)
        self.assertEqual(re.sub(r"\s+", " ", narrow.strip()), re.sub(r"\s+", " ", piped.strip()))
        self.cli("prune")

    def test_start_replace_stops_running_task_and_handles_absent_exited_and_failed(self):
        # Replace on an absent name starts normally.
        res = self.cli("start", "--replace", "web", "--", sys.executable, "-c",
                       "import time; print('first', flush=True); time.sleep(120)")
        self.assertEqual((res.stdout, res.stderr), (b"web\n", b""))
        first = self.track("web")
        self.wait_log(b"first")

        # Replace on a running task stops the old process group and discards old log.
        with self.log_path().open("rb") as old_log:
            res = self.cli("s", "web", "-r", "--", sys.executable, "-c",
                           "import time; print('second', flush=True); time.sleep(120)")
            self.assertEqual((res.stdout, res.stderr), (b"web\n", b""))
            second = self.track("web")
            self.wait_log(b"second")
            self.assertNotEqual(second["process_identity"]["pid"], first["process_identity"]["pid"])
            self.assertNotEqual(second["run_id"], first["run_id"])
            self.assertNotEqual(os.fstat(old_log.fileno()).st_ino, self.log_path().stat().st_ino)
            self.assertEqual(old_log.read(), b"first\n")
        with self.assertRaises(ProcessLookupError):
            os.kill(first["process_identity"]["pid"], 0)

        # Replace on an exited task works cleanly.
        self.cli("stop", "web")
        self.cli("start", "-r", "web", "--", sys.executable, "-c",
                 "import time; print('third', flush=True); time.sleep(120)")
        third = self.track("web")
        self.wait_log(b"third")

        # Replace refuses stale or damaged records without stopping or modifying them.
        stale = deepcopy(third)
        stale["process_identity"]["start_marker"] += "-wrong"
        self.save(stale)
        before = (self.directory() / "meta.json").read_bytes()
        self.cli("start", "--replace", "web", "--", TRUE, expect=1)
        self.assertEqual((self.directory() / "meta.json").read_bytes(), before)
        os.kill(third["process_identity"]["pid"], 0)

        (self.directory() / "meta.json").write_text("{broken")
        self.cli("start", "--replace", "web", "--", TRUE, expect=1)
        self.assertEqual((self.directory() / "meta.json").read_text(), "{broken")
        os.kill(third["process_identity"]["pid"], 0)

        # Restore valid record, then replace with a failing command: stops old run, saves failed diagnostics.
        self.save(third)
        result = self.cli("start", "--replace", "web", "--", str(self.base / "missing"), expect=1)
        self.assertIn(b"bgx: web:", result.stderr)
        with self.assertRaises(ProcessLookupError):
            os.kill(third["process_identity"]["pid"], 0)
        self.assertEqual(self.record()["state"], "failed")
        self.assertEqual(self.cli("log", "web").stdout, b"")
        self.cli("rm", "web")

    def test_start_cwd_runs_in_target_directory_and_preserves_relative_state_home(self):
        target = self.base / "target dir"
        target.mkdir()
        link = self.base / "target-link"
        link.symlink_to(target)
        script = target / "show-cwd"
        script.write_text("#!/bin/sh\npwd -P\n")
        script.chmod(0o700)

        # Explicit name with symlinked --cwd resolves physical cwd, runs ./script relative to it,
        # and keeps relative BGX_STATE_HOME anchored to caller's original cwd.
        rel_env = dict(self.env, BGX_STATE_HOME="state")
        res = self.cli("start", "--cwd", str(link), "web", "--", "./show-cwd",
                       cwd=self.base, env=rel_env)
        self.assertEqual(res.stdout, b"web\n")
        self.track("web")
        self.wait_exited("web")
        self.assertEqual(self.record("web")["cwd"], str(target))
        self.assertEqual(self.cli("log", "web").stdout.decode().strip(), str(target))
        self.assertFalse((target / "state").exists())

        # Restart keeps the recorded --cwd directory.
        self.cli("restart", "web", cwd=self.cwd, env=self.env)
        self.track("web")
        self.wait_exited("web")
        self.assertEqual(self.cli("log", "web").stdout.decode().strip(), str(target))

        # Automatic name with -C works too.
        auto = self.cli("s", "-C", str(target), "--", "./show-cwd").stdout.decode().strip()
        self.track(auto)
        self.wait_exited(auto)
        self.assertEqual(self.record(auto)["cwd"], str(target))
        self.assertEqual(self.cli("log", auto).stdout.decode().strip(), str(target))

        # Combine --replace and -C on a running task.
        self.start("worker")
        self.cli("start", "worker", "-r", "-C", str(target), "--", "./show-cwd")
        self.track("worker")
        self.wait_exited("worker")
        self.assertEqual(self.record("worker")["cwd"], str(target))

        # Invalid --cwd fails without creating state or stopping a running task during --replace.
        fresh_state = self.base / "fresh-state"
        fresh_env = dict(self.env, BGX_STATE_HOME=str(fresh_state))
        regular = self.base / "not-a-dir"
        regular.write_text("file")
        for bad in [str(self.base / "no-such-dir"), str(regular)]:
            res = self.cli("start", "--cwd", bad, "web", "--", TRUE, env=fresh_env, expect=1)
            self.assertIn(b"enter working directory", res.stderr)
            self.assertFalse(fresh_state.exists())

        live = self.start("live")
        before = (self.directory("live") / "meta.json").read_bytes()
        res = self.cli("start", "--replace", "--cwd", str(self.base / "no-such-dir"),
                       "live", "--", TRUE, expect=1)
        self.assertIn(b"enter working directory", res.stderr)
        self.assertEqual((self.directory("live") / "meta.json").read_bytes(), before)
        os.kill(live["process_identity"]["pid"], 0)
        if os.geteuid() != 0:
            blocked = self.base / "no-exec-dir"
            blocked.mkdir()
            blocked.chmod(0o400)
            try:
                res = self.cli("start", "--replace", "-C", str(blocked), "live", "--", TRUE, expect=1)
                self.assertIn(b"enter working directory", res.stderr)
                os.kill(live["process_identity"]["pid"], 0)
            finally:
                blocked.chmod(0o700)
        self.cli("stop", "live")
        self.cli("prune")

    def test_pwd_updates_on_cwd_change_and_preserves_valid_logical_pwd(self):
        dir_a = self.base / "dir-a"
        dir_b = self.base / "dir-b"
        dir_a.mkdir()
        dir_b.mkdir()
        link_a = self.base / "link-a"
        link_a.symlink_to(dir_a)
        code = "import os; print(os.getcwd()); print(os.environ.get('PWD', ''))"

        # start -C updates stale caller PWD to the recorded directory.
        caller_env = dict(self.env, PWD=str(self.cwd))
        self.cli("start", "a", "-C", str(dir_a), "--", sys.executable, "-c", code,
                 cwd=self.cwd, env=caller_env)
        self.track("a")
        self.wait_exited("a")
        self.assertEqual(self.cli("log", "a").stdout.decode().splitlines(), [str(dir_a), str(dir_a)])

        self.cli("start", "b", "-C", str(dir_b), "--", sys.executable, "-c", code,
                 cwd=self.cwd, env=caller_env)
        self.track("b")
        self.wait_exited("b")
        self.assertEqual(self.cli("log", "b").stdout.decode().splitlines(), [str(dir_b), str(dir_b)])

        # Batch restart from another directory sets each task's PWD to its own cwd.
        self.cli("restart", "a", "b", cwd=self.cwd, env=caller_env)
        self.track("a")
        self.track("b")
        self.wait_exited("a")
        self.wait_exited("b")
        self.assertEqual(self.cli("log", "a").stdout.decode().splitlines(), [str(dir_a), str(dir_a)])
        self.assertEqual(self.cli("log", "b").stdout.decode().splitlines(), [str(dir_b), str(dir_b)])

        # Without -C, a valid logical symlink PWD matching '.' is preserved.
        logical_env = dict(self.env, PWD=str(link_a))
        self.cli("start", "sym", "--", sys.executable, "-c", code, cwd=link_a, env=logical_env)
        self.track("sym")
        self.wait_exited("sym")
        self.assertEqual(self.cli("log", "sym").stdout.decode().splitlines(), [str(dir_a), str(link_a)])

        # Stale or missing PWD without -C is synced to the actual working directory.
        for label, extra_env in [
            ("stale", dict(self.env, PWD=str(self.cwd))),
            ("unset", {k: v for k, v in self.env.items() if k != "PWD"}),
        ]:
            self.cli("start", label, "--", sys.executable, "-c", code, cwd=dir_a, env=extra_env)
            self.track(label)
            self.wait_exited(label)
            self.assertEqual(self.cli("log", label).stdout.decode().splitlines(), [str(dir_a), str(dir_a)])

        self.cli("prune")

    def test_start_replace_and_cwd_argument_validation_and_forwarding(self):
        for args in [
            ("start", "--replace", "--", TRUE),
            ("s", "-r", "--", TRUE),
            ("start", "-r", "--replace", "web", "--", TRUE),
            ("start", "--cwd"),
            ("start", "--cwd", "--", TRUE),
            ("start", "-C", "", "web", "--", TRUE),
            ("start", "-C", str(self.cwd), "--cwd", str(self.cwd), "web", "--", TRUE),
            ("start", "--bogus", "web", "--", TRUE),
            ("start", "web", "-r", "extra", "--", TRUE),
        ]:
            with self.subTest(args=args):
                self.cli(*args, expect=2)
        self.assertFalse(self.state.exists())

        # Help takes precedence before -- without side effects.
        expected = self.cli("help", "start").stdout
        for args in [("start", "--replace", "--help"), ("start", "-C", str(self.cwd), "-h")]:
            self.assertEqual(self.cli(*args).stdout, expected)
        self.assertFalse(self.state.exists())

        # Options after -- are forwarded verbatim to the program.
        forwarded = ["-r", "--replace", "-C", "/tmp", "--cwd", "."]
        code = "import json,sys; print(json.dumps(sys.argv[1:]),flush=True)"
        self.cli("start", "web", "--", sys.executable, "-c", code, *forwarded)
        self.track("web")
        self.wait_exited("web")
        self.assertEqual(json.loads(self.cli("log", "web").stdout), forwarded)
        self.cli("rm", "web")

    def test_list_json_and_quiet_modes(self):
        live = self.start("live")
        self.start("done")
        self.cli("stop", "done")
        self.cli("start", "failed", "--", str(self.base / "missing"), expect=1)
        stale = self.start("stale")
        changed = deepcopy(stale)
        changed["process_identity"]["start_marker"] += "-wrong"
        self.save(changed, "stale")
        self.cli("start", "group", "--", "/bin/sh", "-c", "sleep 120 & echo ready $!")
        group = self.track("group")
        self.wait_log(b"ready", "group")
        leader = group["process_identity"]["pid"]
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            st = subprocess.run(["ps", "-o", "stat=", "-p", str(leader)],
                                capture_output=True, timeout=1).stdout.strip()
            if not st or st.startswith(b"Z"):
                break
            time.sleep(0.01)
        else:
            self.fail("group leader did not exit")
        self.start("broken")
        self.cli("stop", "broken")
        (self.directory("broken") / "meta.json").write_text("{broken")

        # Partial list with damaged record still produces valid JSON and quiet lines, exiting 1.
        res = self.cli("list", "--json", expect=1)
        self.assertIn(b"bgx: broken:", res.stderr)
        items = {item["name"]: item for item in json.loads(res.stdout)}
        self.assertEqual(set(items), {"broken", "done", "failed", "group", "live", "stale"})
        self.assertEqual(items["broken"]["status"], "unknown")
        self.assertIn("invalid JSON", items["broken"]["error"])
        self.assertEqual(items["live"]["status"], "running")
        self.assertEqual(items["live"]["launch"], "started")
        self.assertEqual(items["live"]["run_id"], live["run_id"])
        self.assertEqual(items["live"]["pid"], live["process_identity"]["pid"])
        self.assertEqual(items["live"]["pgid"], live["process_identity"]["process_group"])
        self.assertIs(items["live"]["leader_alive"], True)
        self.assertGreaterEqual(items["live"]["uptime_seconds"], 0)
        self.assertEqual(items["live"]["cwd"], str(self.cwd))
        self.assertEqual(items["live"]["log"], str(self.log_path("live")))
        self.assertEqual(items["live"]["log_size"], self.log_path("live").stat().st_size)
        self.assertIsNone(items["live"]["error"])
        self.assertIsNone(items["live"]["reason"])

        self.assertEqual(items["group"]["status"], "running")
        self.assertIsNone(items["group"]["pid"])
        self.assertEqual(items["group"]["pgid"], leader)
        self.assertEqual(items["group"]["recorded_pid"], leader)
        self.assertIs(items["group"]["leader_alive"], False)

        self.assertEqual(items["done"]["status"], "exited")
        self.assertIsNone(items["done"]["pid"])
        self.assertIsNone(items["done"]["pgid"])
        self.assertIsNone(items["done"]["leader_alive"])
        self.assertIsNone(items["done"]["uptime_seconds"])

        self.assertEqual(items["failed"]["status"], "exited")
        self.assertEqual(items["failed"]["launch"], "failed")
        self.assertIsNone(items["failed"]["recorded_pid"])
        self.assertIn("execute", items["failed"]["error"])

        self.assertEqual(items["stale"]["status"], "stale")
        self.assertIn("start marker", items["stale"]["reason"])

        running_json = self.cli("ls", "--running", "--json", expect=1)
        self.assertEqual([item["name"] for item in json.loads(running_json.stdout)], ["group", "live"])
        quiet_all = self.cli("list", "-q", expect=1)
        self.assertEqual(quiet_all.stdout.decode().splitlines(),
                         ["broken", "done", "failed", "group", "live", "stale"])
        quiet_running = self.cli("ls", "--running", "--quiet", expect=1)
        self.assertEqual(quiet_running.stdout.decode().splitlines(), ["group", "live"])

        # Clean state returns exit 0 with empty stderr.
        self.cli("rm", "broken", "--force")
        clean = self.cli("list", "--json")
        self.assertEqual(clean.stderr, b"")
        self.assertEqual([item["name"] for item in json.loads(clean.stdout)],
                         ["done", "failed", "group", "live", "stale"])
        self.save(stale, "stale")
        self.cli("stop", "--all")
        self.cli("prune")

    def test_info_json_handles_all_states_and_errors(self):
        live = self.start("web")
        for args in [("info", "web", "--json"), ("info", "--json", "web")]:
            res = self.cli(*args)
            self.assertEqual(res.stderr, b"")
            data = json.loads(res.stdout)
            self.assertEqual(data["name"], "web")
            self.assertEqual(data["status"], "running")
            self.assertEqual(data["launch"], "started")
            self.assertEqual(data["run_id"], live["run_id"])
            self.assertEqual(data["pid"], live["process_identity"]["pid"])
            self.assertEqual(data["pgid"], live["process_identity"]["process_group"])
            self.assertEqual(data["recorded_pid"], live["process_identity"]["pid"])
            self.assertEqual(data["recorded_pgid"], live["process_identity"]["process_group"])
            self.assertIs(data["leader_alive"], True)
            self.assertEqual(data["started_at"], live["started_at"])
            self.assertGreaterEqual(data["uptime_seconds"], 0)
            self.assertEqual(data["cwd"], str(self.cwd))
            self.assertEqual(data["argv"], live["argv"])
            self.assertEqual(data["log"], str(self.log_path("web")))
            self.assertEqual(data["log_size"], self.log_path("web").stat().st_size)
            self.assertIsNone(data["error"])
            self.assertIsNone(data["reason"])

        self.cli("stop", "web")
        self.log_path("web").unlink()
        exited = json.loads(self.cli("info", "web", "--json").stdout)
        self.assertEqual(exited["status"], "exited")
        self.assertIsNone(exited["pid"])
        self.assertIsNone(exited["log_size"])
        self.assertEqual(exited["recorded_pid"], live["process_identity"]["pid"])

        res = self.cli("info", "missing", "--json", expect=1)
        self.assertEqual(res.stdout, b"")
        self.assertIn(b"instance not found", res.stderr)
        self.cli("rm", "web")

    def test_log_path_returns_raw_absolute_path_and_validates_files(self):
        spaced_state = self.base / "state with spaces"
        env = dict(self.env, BGX_STATE_HOME=str(spaced_state))
        res = self.cli("log", "--path", "missing", env=env, expect=1)
        self.assertEqual(res.stdout, b"")
        self.assertIn(b"instance not found", res.stderr)
        self.assertFalse(spaced_state.exists())

        self.cli("start", "web", "--", "/bin/echo", "hello-log", env=env)
        record = json.loads((spaced_state / "instances/web/meta.json").read_text())
        self.groups.add(record["process_identity"]["process_group"])
        expected = spaced_state / "instances/web/output.log"
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if expected.exists() and expected.read_bytes() == b"hello-log\n":
                break
            time.sleep(0.01)
        else:
            self.fail(f"expected log output was never written: {expected.read_bytes()!r}")
        self.cli("stop", "web", env=env)
        for args in [("log", "--path", "web"), ("log", "web", "-p")]:
            res = self.cli(*args, env=env)
            self.assertEqual(res.stderr, b"")
            self.assertEqual(res.stdout.decode(), f"{expected}\n")
            self.assertEqual(Path(res.stdout.decode().rstrip("\n")).read_bytes(), b"hello-log\n")

        # Works on read-only state without state.lock.
        (spaced_state / "state.lock").unlink()
        dirs = [spaced_state, spaced_state / "instances", spaced_state / "instances/web"]
        files = [spaced_state / "instances/web/meta.json", expected]
        try:
            for d in dirs:
                d.chmod(0o500)
            for f in files:
                f.chmod(0o400)
            res = self.cli("log", "web", "--path", env=env)
            self.assertEqual(res.stdout.decode(), f"{expected}\n")
            self.assertFalse((spaced_state / "state.lock").exists())
        finally:
            for d in dirs:
                d.chmod(0o700)
            for f in files:
                f.chmod(0o600)

        # Rejects missing log, symlinked log, and damaged metadata.
        outside = self.base / "outside.log"
        outside.write_text("secret")
        expected.unlink()
        self.assertEqual(self.cli("log", "--path", "web", env=env, expect=1).stdout, b"")
        expected.symlink_to(outside)
        self.assertEqual(self.cli("log", "--path", "web", env=env, expect=1).stdout, b"")
        expected.unlink()
        expected.write_text("ok")
        (spaced_state / "instances/web/meta.json").write_text("{broken")
        self.assertEqual(self.cli("log", "--path", "web", env=env, expect=1).stdout, b"")

    def test_inherited_file_descriptors_are_closed(self):
        import fcntl
        with open(self.base / "sentinel", "w") as file:
            fd = fcntl.fcntl(file.fileno(), fcntl.F_DUPFD, 100)
            try:
                code = (
                    "import os,time\n"
                    "try:\n os.fstat(100); print('leaked',flush=True)\n"
                    "except OSError:\n print('ready closed',flush=True)\n"
                    "time.sleep(120)\n"
                )
                self.cli("start", "web", "--", sys.executable, "-c", code, pass_fds=(fd,))
                self.track()
                self.assertIn(b"ready closed", self.wait_log(b"ready"))
            finally:
                os.close(fd)

if __name__ == "__main__":
    unittest.main()
