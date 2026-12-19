"""Uses the mynah program built at the repository root, or the one MYNAH_BIN names.
From the python folder:  python3 -m unittest discover -s tests"""

import asyncio
import contextlib
import os
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import mynah  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(HERE))
FIXTURES = os.path.join(ROOT, "test", "embed")
BIN = os.environ.get("MYNAH_BIN") or os.path.join(ROOT, "mynah.exe" if sys.platform == "win32" else "mynah")
OPTS = {"bin": BIN, "cwd": FIXTURES}


def alive(pid):
    if sys.platform == "win32":
        import subprocess
        out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
        return str(pid) in out
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    # a process that has ended but is not yet reaped by its parent is not running
    try:
        import subprocess
        state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
        return state != "" and not state.startswith("Z")
    except OSError:
        return True


def wait_for(check, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if check():
            return True
        time.sleep(0.05)
    return check()


class Hang:
    """hang.myn starts an agent that never answers and writes its process id to this file"""

    def __init__(self):
        self.dir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.dir.name, "pid")

    def read(self):
        try:
            with open(self.path) as f:
                return f.read()
        except FileNotFoundError:
            return ""

    def started(self):
        return self.read() != ""

    def assert_stopped(self, test):
        test.assertTrue(wait_for(self.started, 5), "the agent did not start")
        pid = int(self.read())
        test.assertTrue(wait_for(lambda: not alive(pid), 5), f"the agent {pid} is still running")
        self.dir.cleanup()


class RunTest(unittest.TestCase):
    def test_args_and_json_input(self):
        r = mynah.run("echo.myn", args=["a", 3], input={"text": "hi", "n": [1, 2]}, **OPTS)
        self.assertEqual(r.lines[0], "before")
        self.assertEqual(r.json(), {"args": ["a", "3"], "req": {"text": "hi", "n": [1, 2]}})

    def test_no_input(self):
        self.assertEqual(mynah.run("echo.myn", **OPTS).json(), {"args": [], "req": None})

    def test_runtime_error(self):
        with self.assertRaises(mynah.MynahError) as cm:
            mynah.run("runtime_error.myn", **OPTS)
        e = cm.exception
        self.assertEqual((e.kind, e.exit_code), ("runtime", 70))
        self.assertIn("Runtime error: cannot assign past the end of a list", str(e))
        self.assertEqual(e.stdout.strip(), "partial")

    def test_compile_error(self):
        with self.assertRaises(mynah.MynahError) as cm:
            mynah.run("compile_error.myn", **OPTS)
        self.assertEqual((cm.exception.kind, cm.exception.exit_code), ("compile", 65))

    def test_script_name_starting_with_dash(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "-d"), "w") as f:
                f.write('print("dash")\n')
            self.assertEqual(mynah.run("-d", bin=BIN, cwd=d).lines, ["dash"])

    def test_missing_script_and_program(self):
        with self.assertRaises(mynah.MynahError) as cm:
            mynah.run("no-such-script.myn", **OPTS)
        self.assertEqual(cm.exception.kind, "file")
        with self.assertRaises(mynah.MynahError) as cm:
            mynah.run("echo.myn", bin="no-such-mynah-program", cwd=FIXTURES)
        self.assertEqual(cm.exception.kind, "spawn")

    def test_timeout_stops_the_agent(self):
        hang = Hang()
        with self.assertRaises(mynah.MynahError) as cm:
            mynah.run("hang.myn", args=[hang.path], timeout=1, **OPTS)
        self.assertEqual(cm.exception.kind, "timeout")
        hang.assert_stopped(self)


class StreamTest(unittest.TestCase):
    def test_line_before_the_end(self):
        start = time.monotonic()
        seen = [(line, time.monotonic() - start) for line in mynah.stream("slow.myn", **OPTS)]
        self.assertEqual([s[0] for s in seen], ["first", "second"])
        self.assertLess(seen[0][1], 0.7)
        self.assertGreaterEqual(seen[1][1], 0.9)

    def test_error_at_the_end(self):
        seen = []
        with self.assertRaises(mynah.MynahError) as cm:
            for line in mynah.stream("runtime_error.myn", **OPTS):
                seen.append(line)
        self.assertEqual(cm.exception.kind, "runtime")
        self.assertEqual(seen, ["partial"])

    def test_leaving_early_stops_the_agent(self):
        hang = Hang()
        with contextlib.closing(mynah.stream("hang.myn", args=[hang.path], **OPTS)) as lines:
            for line in lines:
                self.assertEqual(line, "started")
                wait_for(hang.started, 5)
                break
        hang.assert_stopped(self)

    def test_timeout(self):
        hang = Hang()
        with self.assertRaises(mynah.MynahError) as cm:
            for _ in mynah.stream("hang.myn", args=[hang.path], timeout=1, **OPTS):
                pass
        self.assertEqual(cm.exception.kind, "timeout")
        hang.assert_stopped(self)


class AsyncTest(unittest.IsolatedAsyncioTestCase):
    async def test_arun(self):
        r = await mynah.arun("echo.myn", args=["x"], input={"n": 1}, **OPTS)
        self.assertEqual(r.json(), {"args": ["x"], "req": {"n": 1}})

    async def test_arun_error(self):
        with self.assertRaises(mynah.MynahError) as cm:
            await mynah.arun("runtime_error.myn", **OPTS)
        self.assertEqual(cm.exception.kind, "runtime")

    async def test_arun_timeout(self):
        hang = Hang()
        with self.assertRaises(mynah.MynahError) as cm:
            await mynah.arun("hang.myn", args=[hang.path], timeout=1, **OPTS)
        self.assertEqual(cm.exception.kind, "timeout")
        await asyncio.to_thread(hang.assert_stopped, self)

    async def test_arun_cancel_stops_the_agent(self):
        hang = Hang()
        task = asyncio.create_task(mynah.arun("hang.myn", args=[hang.path], **OPTS))
        await asyncio.to_thread(wait_for, hang.started, 5)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        await asyncio.to_thread(hang.assert_stopped, self)

    async def test_astream(self):
        start = time.monotonic()
        seen = []
        async for line in mynah.astream("slow.myn", **OPTS):
            seen.append((line, time.monotonic() - start))
        self.assertEqual([s[0] for s in seen], ["first", "second"])
        self.assertLess(seen[0][1], 0.7)

    async def test_astream_leaving_early_stops_the_agent(self):
        hang = Hang()
        lines = mynah.astream("hang.myn", args=[hang.path], **OPTS)
        async with contextlib.aclosing(lines):
            async for line in lines:
                self.assertEqual(line, "started")
                await asyncio.to_thread(wait_for, hang.started, 5)
                break
        await asyncio.to_thread(hang.assert_stopped, self)


if __name__ == "__main__":
    unittest.main()
