"""Tests for per-code-object JIT selection (Python/jit_selection.c)."""

import csv
import glob
import os
import textwrap
import unittest

from test.support import import_helper, os_helper, requires_jit_enabled
from test.support.script_helper import (assert_python_failure,
                                        assert_python_ok)

import_helper.import_module("_testinternalcapi")

# Low thresholds, so that every trigger fires quickly.
THRESHOLDS = {
    "PYTHON_JIT_JUMP_BACKWARD_INITIAL_VALUE": "63",
    "PYTHON_JIT_RESUME_INITIAL_VALUE": "63",
    "PYTHON_JIT_SIDE_EXIT_INITIAL_VALUE": "63",
}

LOOP = """\
def loop():
    total = 0
    for i in range(5000):
        total += i
    return total
print(loop())
"""

# Recursion instead of a loop: only the function entry can start a trace.
ENTRY = """\
def entry(n):
    if n:
        return entry(n - 1) + 1
    return 0
print(entry(500))
"""

# The branch in callee() flips after the trace of caller() was recorded, so
# its guard fails and a side exit in callee() becomes hot.
SIDE_EXIT = """\
def callee(i):
    if i < 1000:
        return 1
    return 2
def caller():
    total = 0
    for i in range(5000):
        total += callee(i)
    return total
print(caller())
"""

SEMANTICS = """\
import asyncio
def raising(n):
    out = 0
    for i in range(n):
        try:
            if i % 7 == 0:
                raise ValueError(i)
            out += i
        except ValueError as e:
            out -= e.args[0]
        finally:
            out += 1
    return out
def gen(n):
    for i in range(n):
        yield i * 2
async def coro(n):
    total = 0
    for i in range(n):
        total += i
        if i % 500 == 0:
            await asyncio.sleep(0)
    return total
async def agen(n):
    for i in range(n):
        yield i
async def consume(n):
    return [x async for x in agen(n) if x % 400 == 0]
def outer(k):
    def inner(x):
        return x + k
    return inner
def shared():
    f, g = outer(1), outer(10)
    assert f.__code__ is g.__code__
    return sum(f(i) - g(i) for i in range(2000))
def types():
    total = 0
    for x in [1] * 1000 + [1.5] * 1000 + [True] * 1000:
        total += x
    return total
def recursive(n):
    return n if n < 2 else recursive(n - 1) + recursive(n - 2)
print(raising(3000), sum(gen(3000)), asyncio.run(coro(3000)),
      asyncio.run(consume(3000)), shared(), types(), recursive(18))
"""


@requires_jit_enabled
class JitSelectionTests(unittest.TestCase):

    def setUp(self):
        self.dir = self.enterContext(os_helper.temp_dir())

    def write(self, name, text):
        path = os.path.join(self.dir, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(textwrap.dedent(text))
        return path

    def run_script(self, script, blocklist=None, **env):
        """Run a script; return its output and its log as {qualname: row}."""
        for old in glob.glob(os.path.join(self.dir, "log.*")):
            os.unlink(old)
        env = THRESHOLDS | {
            "PYTHON_JIT": "1",
            "PYTHON_JIT_SELECT_LOG": os.path.join(self.dir, "log"),
        } | env
        if blocklist is not None:
            env["PYTHON_JIT_BLOCKLIST"] = self.write(
                "blocklist.txt", "\n".join(blocklist) + "\n")
        _, out, _ = assert_python_ok(script, **env)
        [log] = glob.glob(os.path.join(self.dir, "log.*"))
        with open(log, encoding="utf-8") as f:
            rows = csv.DictReader((l for l in f if not l.startswith("#")),
                                  delimiter="\t", quoting=csv.QUOTE_NONE)
            base = os.path.basename(script)
            return out, {r["qualname"]: r for r in rows
                         if os.path.basename(r["filename"]) == base}

    def check_trigger(self, source, qualname, line, column):
        script = self.write("script.py", source)
        expected, log = self.run_script(script)
        self.assertEqual(log[qualname]["status"], "allowed")
        self.assertGreater(int(log[qualname][column]), 0)

        out, log = self.run_script(script, [f"script.py:{qualname}:{line}"])
        self.assertEqual(out, expected)
        row = log[qualname]
        self.assertEqual(row["status"], "disabled")
        for name in ("started_loop", "started_entry", "started_side_exit",
                     "compiled"):
            self.assertEqual(row[name], "0", name)
        return log

    def test_loop(self):
        self.check_trigger(LOOP, "loop", 1, "started_loop")

    def test_entry(self):
        self.check_trigger(ENTRY, "entry", 1, "started_entry")

    def test_side_exit(self):
        log = self.check_trigger(SIDE_EXIT, "callee", 1, "started_side_exit")
        # The caller must still be traced, or no side exit was reachable.
        self.assertGreater(int(log["caller"]["compiled"]), 0)

    def test_disabled_callee_is_inlined_in_callers_trace(self):
        script = self.write("script.py", """\
            import _opcode
            def callee(i):
                return i + 1
            def caller():
                total = 0
                for i in range(5000):
                    total += callee(i)
                return total
            # No global may be assigned after the trace is made: it depends on
            # the globals and would be invalidated.
            def uop_names(code):
                for i in range(0, len(code.co_code), 2):
                    try:
                        executor = _opcode.get_executor(code, i)
                    except ValueError:
                        continue
                    yield from (uop[0] for uop in executor)
            caller()
            print(*uop_names(caller.__code__))
            """)
        out, log = self.run_script(script, ["script.py:callee:2"])
        self.assertEqual(log["callee"]["status"], "disabled")
        self.assertIn(b"_PUSH_FRAME", out)
        allowed_out, _ = self.run_script(script)
        self.assertEqual(out, allowed_out)

    def test_decision_is_recomputed_for_copies(self):
        script = self.write("script.py", """\
            import marshal
            from _testinternalcapi import jit_is_disabled
            def f(): pass
            code = f.__code__
            print(jit_is_disabled(code),
                  jit_is_disabled(code.replace(co_consts=code.co_consts)),
                  jit_is_disabled(code.replace(co_name="g", co_qualname="g")),
                  jit_is_disabled(marshal.loads(marshal.dumps(code))),
                  code == code.replace(co_qualname="g"))
            """)
        out, _ = self.run_script(script, ["script.py:f:3"])
        self.assertEqual(out.split(), [b"True", b"True", b"False", b"True",
                                       b"True"])

    def test_decision_is_not_stored_in_pyc(self):
        self.write("mod.py", "def f(): pass\n")
        script = self.write("script.py", """\
            import mod
            from _testinternalcapi import jit_is_disabled
            print(jit_is_disabled(mod.f.__code__))
            """)
        def pyc_bytes():
            [pyc] = glob.glob(os.path.join(self.dir, "__pycache__", "mod.*"))
            with open(pyc, "rb") as f:
                return f.read()
        env = {"PYTHONDONTWRITEBYTECODE": ""}
        out, _ = self.run_script(script, ["mod.py:f:1"], **env)
        self.assertEqual(out.strip(), b"True")
        blocked = pyc_bytes()
        out, _ = self.run_script(script, **env)
        self.assertEqual(out.strip(), b"False")
        self.assertEqual(pyc_bytes(), blocked)

    def test_filename_matching(self):
        script = self.write("script.py", "def f(): pass\n")
        path = os.path.realpath(script)
        for entry, status in [
            (f"{path}:f:1", "disabled"),
            ("script.py:f:1", "disabled"),
            ("ript.py:f:1", "unmatched"),
            ("script.py:f:2", "unmatched"),
            ("script.py:g:1", "unmatched"),
        ]:
            with self.subTest(entry=entry):
                self.run_script(script, [entry])
                [log] = glob.glob(os.path.join(self.dir, "log.*"))
                with open(log, encoding="utf-8") as f:
                    self.assertIn(f"\n{status}\t", f.read())

    def test_comments_and_blank_lines(self):
        script = self.write("script.py", LOOP)
        _, log = self.run_script(script, ["# comment", "", "script.py:loop:1"])
        self.assertEqual(log["loop"]["status"], "disabled")

    def test_frozen_module(self):
        script = self.write("script.py", """\
            import importlib._bootstrap as b
            from _testinternalcapi import jit_is_disabled
            print(jit_is_disabled(b._find_and_load.__code__),
                  b._find_and_load.__code__.co_filename,
                  b._find_and_load.__code__.co_firstlineno)
            """)
        out, _ = self.run_script(script)
        flag, rest = out.decode().split(" ", 1)
        self.assertEqual(flag, "False")
        filename, line = rest.strip().rsplit(" ", 1)
        out, _ = self.run_script(script, [f"{filename}:_find_and_load:{line}"])
        self.assertStartsWith(out.decode(), "True")

    def test_invalid_blocklist_is_fatal(self):
        for line in ("f", "script.py:f", "script.py:f:", "script.py:f:x",
                     ":f:1", "script.py::1", "script.py:f:-1",
                     "script.py:f:99999999999"):
            with self.subTest(line=line):
                path = self.write("blocklist.txt", line + "\n")
                _, _, err = assert_python_failure(
                    "-c", "pass", PYTHON_JIT_BLOCKLIST=path)
                self.assertIn(b"PYTHON_JIT_BLOCKLIST: invalid line", err)

    def test_missing_blocklist_is_fatal(self):
        path = os.path.join(self.dir, "missing")
        _, _, err = assert_python_failure(
            "-c", "pass", PYTHON_JIT_BLOCKLIST=path)
        self.assertIn(b"PYTHON_JIT_BLOCKLIST: cannot open file", err)

    def test_program_results_are_preserved(self):
        script = self.write("script.py", SEMANTICS)

        def identities(code):
            yield f"script.py:{code.co_qualname}:{code.co_firstlineno}"
            for const in code.co_consts:
                if hasattr(const, "co_code"):
                    yield from identities(const)

        everything = list(identities(compile(SEMANTICS, "script.py", "exec")))
        expected, _ = self.run_script(script, PYTHON_JIT="0")
        out, log = self.run_script(script)
        self.assertEqual(out, expected)
        self.assertGreater(sum(int(r["compiled"]) for r in log.values()), 0)
        out, log = self.run_script(script, everything)
        self.assertEqual(out, expected)
        self.assertEqual({r["status"] for r in log.values()}, {"disabled"})
        self.assertEqual(sum(int(r["compiled"]) for r in log.values()), 0)
        for identity in everything:
            with self.subTest(identity=identity):
                out, _ = self.run_script(script, [identity])
                self.assertEqual(out, expected)


if __name__ == "__main__":
    unittest.main()
