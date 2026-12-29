"""Run both native completion functions against an isolated bgx registry."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get("BGX_BIN", ROOT / "build/bgx")).resolve()

BASH = r'''
source "$1"
shift
complete -p bgx >/dev/null || exit 1
COMP_WORDS=("$@")
COMP_CWORD=$((${#COMP_WORDS[@]} - 1))
_bgx_complete
for candidate in "${COMPREPLY[@]}"; do printf '%s\n' "$candidate"; done
'''
ZSH = r'''
fpath=("$1" $fpath)
shift
autoload -Uz _bgx
words=("$@")
CURRENT=${#words}
# compadd normally submits matches to ZLE. Capture them with its literal-prefix
# behavior here so the real autoloaded function can run without an interactive UI.
compadd() {
  [[ $1 == -- ]] || return 1
  shift
  local candidate
  for candidate in "$@"; do
    [[ $candidate == "${words[CURRENT]}"* ]] && print -r -- "$candidate"
  done
  return 0
}
_bgx
'''


class CompletionTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="bgx-completion-")
        self.base = Path(self.temp.name)
        self.state = self.base / "state"
        self.env = dict(os.environ, BGX_STATE_HOME=str(self.state))
        self.shells = [shell for shell in ["bash", "zsh"] if shutil.which(shell)]
        if not self.shells:
            self.temp.cleanup()
            self.skipTest("requires bash or zsh")

    def tearDown(self):
        if self.state.exists():
            subprocess.run([str(BINARY), "stop", "--all"], env=self.env,
                           capture_output=True, timeout=10)
        self.temp.cleanup()

    def cli(self, *args):
        result = subprocess.run([str(BINARY), *args], env=self.env, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def complete(self, shell, *args, env=None, cwd=None):
        script = BASH if shell == "bash" else ZSH
        path = ROOT / "completions/bgx.bash" if shell == "bash" else ROOT / "completions"
        flags = ["--noprofile", "--norc"] if shell == "bash" else ["-f"]
        result = subprocess.run([shutil.which(shell), *flags, "-c", script, "completion-test",
                                 str(path), str(BINARY), *args], env=env or self.env,
                                cwd=cwd, capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, (shell, args, result.stderr))
        self.assertEqual(result.stderr, "", (shell, args))
        return set(result.stdout.splitlines())

    def make_runs(self):
        for name in ["web", "Web", "worker", "stop"]:
            self.cli("start", name, "--", "/bin/echo", "done")
            self.cli("stop", name)

    def test_commands_options_and_separator(self):
        commands = {"start", "s", "restart", "stop", "rename", "list", "ls", "info", "log",
                    "remove", "rm", "prune", "help", "version"}
        top_options = {"-h", "--help", "-V", "--version"}
        cases = [(("",), commands), (("-",), top_options),
                 (("help", ""), commands), (("help", "-"), top_options),
                 (("--help", "re"), {"rename", "remove", "restart"}),
                 (("help", "stop", ""), set()),
                 (("s", ""), set()),
                 (("s", "-"), {"--", "-h", "--help", "-r", "--replace", "-C", "--cwd"}),
                 (("start", "-r", "-"), {"--", "-h", "--help", "-C", "--cwd"}),
                 (("start", "-C", "/tmp", "-"), {"--", "-h", "--help", "-r", "--replace"}),
                 (("start", "-r", "-C", "/tmp", "-"), {"--", "-h", "--help"}),
                 (("start", "web", ""), {"--"}),
                 (("start", "web", "-"), {"--", "-h", "--help", "-r", "--replace", "-C", "--cwd"}),
                 (("start", "-r", "web", ""), {"--"}),
                 (("start", "-C", "/tmp", "web", ""), {"--"}),
                 (("start", "web", "--replace", ""), {"--"}),
                 (("start", "--", ""), set()),
                 (("s", "web", "--", "echo", "--"), set()),
                 (("log", "--tail", ""), set()),
                 (("log", "-n", ""), set()),
                 (("log", "web", "-"), {"-h", "--help", "-n", "--tail", "-f", "--follow", "--clear", "-p", "--path"}),
                 (("log", "web", "--c"), {"--clear"}),
                 (("log", "web", "--p"), {"--path"}),
                 (("log", "--clear", "-"), {"-h", "--help"}),
                 (("log", "--path", "-"), {"-h", "--help"}),
                 (("log", "-p", "-"), {"-h", "--help"}),
                 (("log", "--tail", "5", "-"), {"-h", "--help", "-f", "--follow"}),
                 (("log", "-n", "5", "-"), {"-h", "--help", "-f", "--follow"}),
                 (("log", "-f", "-"), {"-h", "--help", "-n", "--tail"}),
                 (("info", "web", "-"), {"-h", "--help", "--json"}),
                 (("info", "--json", "-"), {"-h", "--help"}),
                 (("rm", ""), set()),
                 (("rm", "-"), {"-h", "--help", "--force"}),
                 (("rm", "--force", "-"), {"-h", "--help"}),
                 (("stop", ""), set()),
                 (("stop", "-"), {"-h", "--help", "--all"}),
                 (("stop", "web", "-"), {"-h", "--help"}),
                 (("stop", "--all", ""), set()),
                 (("stop", "--all", "-"), {"-h", "--help"}),
                 (("stop", "--all", "--a"), set()),
                 (("restart", "-"), {"-h", "--help"}),
                 (("prune", ""), set()),
                 (("prune", "-"), {"-h", "--help", "--dry-run"}),
                 (("prune", "--dry-run", "-"), {"-h", "--help"}),
                 (("list", ""), set()),
                 (("list", "-"), {"-h", "--help", "--running", "--json", "-q", "--quiet"}),
                 (("ls", "--r"), {"--running"}),
                 (("ls", "--j"), {"--json"}),
                 (("list", "--running", "-"), {"-h", "--help", "--json", "-q", "--quiet"}),
                 (("list", "--json", "-"), {"-h", "--help", "--running"}),
                 (("list", "-q", "-"), {"-h", "--help", "--running"}),
                 (("ps", ""), set()), (("logs", ""), set())]
        for shell in self.shells:
            for args, expected in cases:
                with self.subTest(shell=shell, args=args):
                    self.assertEqual(self.complete(shell, *args), expected)
        self.assertFalse(self.state.exists())

    def test_names_status_filtering_and_options_separation(self):
        self.make_runs()
        self.cli("start", "live", "--", "/bin/sleep", "120")
        self.cli("start", "live2", "--", "/bin/sleep", "120")
        cases = [
            # Empty prefix completes names only (never -h/--help/--all/--force).
            (("stop", ""), {"live", "live2"}),
            (("stop", "l"), {"live", "live2"}),
            (("stop", "live", ""), {"live2"}),
            (("stop", "w"), set()),  # Exited tasks are omitted for stop.
            (("stop", "--all", ""), set()),
            (("rm", ""), {"web", "Web", "worker", "stop"}),
            (("rm", "l"), set()),  # Running tasks are omitted for rm without --force.
            (("remove", "--force", ""), {"web", "Web", "worker", "stop", "live", "live2"}),
            (("remove", "--force", "web", "w"), {"worker"}),
            (("rm", "Web", "web", "w"), {"worker"}),
            (("restart", ""), {"web", "Web", "worker", "stop", "live", "live2"}),
            (("restart", "w"), {"web", "worker"}),
            (("restart", "web", "w"), {"worker"}),
            (("restart", "web", "worker", "w"), set()),
            (("rename", "w"), {"web", "worker"}),
            (("rename", "web", "w"), set()),
            (("info", "W"), {"Web"}),
            (("info", "--json", "W"), {"Web"}),
            (("info", "web", "w"), set()),
            (("log", "web", "w"), set()),
            (("log", "--path", "w"), {"web", "worker"}),
            (("log", "-p", "w"), {"web", "worker"}),
            (("start", "w"), set()),
            (("start", "-r", ""), {"web", "Web", "worker", "stop", "live", "live2"}),
            (("start", "--replace", "l"), {"live", "live2"}),
            (("start", "-r", "web", ""), {"--"}),
            (("log", "--tail", "5", "w"), {"web", "worker"}),
            (("log", "-n", "5", "w"), {"web", "worker"}),
            (("log", "--clear", "w"), {"web", "worker"}),
            (("rm", "s"), {"stop"}),
        ]
        before = {str(p): p.read_bytes() for p in self.state.rglob("*") if p.is_file()}
        for shell in self.shells:
            for args, expected in cases:
                with self.subTest(shell=shell, args=args):
                    self.assertEqual(self.complete(shell, *args), expected)
        self.assertEqual({str(p): p.read_bytes() for p in self.state.rglob("*") if p.is_file()}, before)

    def test_names_refresh_after_rename_and_removal(self):
        self.make_runs()
        for shell in self.shells:
            self.assertEqual(self.complete(shell, "rm", "w"), {"web", "worker"})
        self.cli("rename", "web", "renamed")
        self.cli("rm", "worker")
        for shell in self.shells:
            self.assertEqual(self.complete(shell, "rm", "w"), set())
            self.assertEqual(self.complete(shell, "rm", "r"), {"renamed"})

    def test_partial_list_and_configured_state(self):
        self.make_runs()
        (self.state / "instances/wrong.name").mkdir()
        (self.state / "instances/web/meta.json").write_text("{broken")
        for shell in self.shells:
            # Damaged record is unknown: included in info/log/rm --force, skipped by plain rm/restart/log --clear.
            self.assertEqual(self.complete(shell, "rm", "w"), {"worker"})
            self.assertEqual(self.complete(shell, "rm", "--force", "w"), {"web", "worker"})
            self.assertEqual(self.complete(shell, "info", "w"), {"web", "worker"})
            self.assertEqual(self.complete(shell, "log", "w"), {"web", "worker"})
            self.assertEqual(self.complete(shell, "log", "--clear", "w"), {"worker"})
            self.assertEqual(self.complete(shell, "restart", "w"), {"worker"})
            other = self.base / "other-state"
            self.assertEqual(self.complete(shell, "rm", "w",
                                           env=dict(self.env, BGX_STATE_HOME=str(other))), set())
            self.assertFalse(other.exists())

    def test_start_cwd_completes_directories(self):
        root = self.base / "dirs"
        (root / "alpha").mkdir(parents=True)
        (root / "beta").mkdir()
        (root / "note.txt").write_text("file")
        for shell in self.shells:
            for args, expected in [
                (("start", "-C", ""), {"alpha", "beta"}),
                (("start", "--cwd", "a"), {"alpha"}),
                (("s", "web", "-C", "b"), {"beta"}),
            ]:
                with self.subTest(shell=shell, args=args):
                    self.assertEqual(self.complete(shell, *args, cwd=root), expected)

    @unittest.skipUnless(shutil.which("zsh"), "requires zsh")
    def test_zsh_compinit_discovers_registration(self):
        result = subprocess.run([shutil.which("zsh"), "-f", "-c", r'''
fpath=("$1" $fpath)
autoload -Uz compinit
compinit -u -D
[[ ${_comps[bgx]} == _bgx ]]
''', "completion-test", str(ROOT / "completions")], env=self.env, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
