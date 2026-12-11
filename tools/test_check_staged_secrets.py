import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from check_staged_secrets import content_findings


ROOT = Path(__file__).resolve().parents[1]
TOKEN = b"ghp_" + b"A" * 36


class SecretHookTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.repo = Path(temp.name)
        self.git("init", "--quiet")
        for name in (".githooks/pre-commit", "tools/check_staged_secrets.py"):
            target = self.repo / name
            target.parent.mkdir()
            target.write_bytes((ROOT / name).read_bytes())
        (self.repo / ".githooks/pre-commit").chmod(0o755)
        self.git("config", "core.hooksPath", ".githooks")

    def git(self, *args, check=True):
        env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        return subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org",
                               *args], cwd=self.repo, env=env, capture_output=True, check=check)

    def test_partial_staging_and_redaction(self):
        target = self.repo / "file with spaces"
        target.write_bytes(TOKEN)
        self.git("add", "--", target.name)
        target.write_bytes(b"safe")
        result = self.git("commit", "-m", "staged secret", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"access key", result.stderr)
        self.assertNotIn(TOKEN, result.stderr)
        self.git("add", "--", target.name)
        target.write_bytes(TOKEN)
        self.git("commit", "-m", "safe staged content")

    def test_filename_rename_and_delete(self):
        target = self.repo / ".env.example"
        target.write_text('API_KEY="<your-api-key>"\n')
        self.git("add", target.name)
        self.git("commit", "-m", "template")
        self.git("mv", target.name, ".env")
        result = self.git("commit", "-m", "local config", check=False)
        self.assertIn(b"credential filename", result.stderr)
        self.git("rm", "-f", ".env")
        self.git("commit", "-m", "remove config")

    def test_chunk_boundary_and_utf16(self):
        target = self.repo / "data.bin"
        target.write_bytes(b"\0" * 65530 + TOKEN.decode().encode("utf-16le"))
        self.git("add", target.name)
        result = self.git("commit", "-m", "binary", check=False)
        self.assertIn(b"access key", result.stderr)

    def test_key_material_and_assignments(self):
        for data in (b"-----BEGIN " + b"OPENSSH PRIVATE KEY-----",
                     b"-----BEGIN " + b"PGP PRIVATE KEY BLOCK-----",
                     b"ssh-ed25519 " + b"AAAA" * 12,
                     b"MY_API_KEY=" + b"z" * 32,
                     b'{"client_secret": "' + b"a1" * 14 + b'"}',
                     b"sk-" + b"A" * 24,
                     b'key = "sk-' + b"a1" * 12 + b'"'):
            self.assertTrue(content_findings(data))
        for safe in (b'API_KEY = os.getenv("MY_API_KEY")',
                     b"tests/conformance/10-concurrency/task-lend-lifetime-reject.bhop",
                     b"foo-sk-not-a-secret-identifier-name"):
            self.assertFalse(content_findings(safe))


if __name__ == "__main__":
    unittest.main()
