"""Run with python3 -B .github/scripts/test_monthly_release.py (no network)."""
import base64
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import monthly_release as m


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.sha = "a" * 40
        self.env = dict(GITHUB_EVENT_NAME="schedule", GITHUB_REF="refs/heads/master",
                        DEFAULT_BRANCH="master", GITHUB_RUN_ID="9", GITHUB_SHA=self.sha,
                        GH_REPO="owner/repo", BUILD_RUN_ID="", STABLE="", MODE="",
                        GITHUB_STEP_SUMMARY="summary", GITHUB_OUTPUT="output")
        repo = dict(full_name="owner/repo")
        self.run_info = dict(id=9, workflow_id=7, head_sha=self.sha, repository=repo,
                             head_repository=repo, head_branch="master", event="schedule",
                             status="in_progress", conclusion=None,
                             created_at="2027-01-01T05:00:00Z")
        self.data = b"# Approved\n"
        self.releases = []
        self.refs = []
        self.names = [".github", "release-notes", "27.01.md"]
        self.calls = []
        self.directory = tempfile.TemporaryDirectory()
        previous = os.getcwd()
        os.chdir(self.directory.name)
        self.addCleanup(self.directory.cleanup)
        self.addCleanup(os.chdir, previous)
        mock = patch.object(m, "api", side_effect=self.api)
        mock.start()
        self.addCleanup(mock.stop)

    def api(self, path, *args):
        self.calls.append(path)
        if path == "actions/runs/9":
            return self.run_info
        if path == "actions/workflows/monthly-release.yml":
            return {"id": 7}
        if path == f"compare/{self.sha}...master?per_page=1":
            return {"merge_base_commit": {"sha": self.sha}}
        if path.startswith("releases?"):
            return [[], self.releases]
        if path == "git/commits/" + self.sha:
            return {"tree": {"sha": "0"}}
        if path.startswith("git/trees/"):
            i = int(path.rsplit("/", 1)[1])
            return dict(truncated=False, tree=[dict(path=self.names[i], sha=str(i+1),
                        type="blob" if i == 2 else "tree", mode="100644")])
        if path == "git/blobs/3":
            return dict(encoding="base64", size=len(self.data),
                        content=base64.b64encode(self.data).decode())
        if path.startswith("git/matching-refs/tags/"):
            return [self.refs]
        if path == "git/refs":
            self.assertEqual(args, ("-f", "ref=refs/tags/27.01", "-f", "sha="+self.sha))
            self.refs.append(dict(ref="refs/tags/27.01", object=dict(type="commit", sha=self.sha)))
            return {}
        self.fail(path)

    def existing(self):
        self.env.update(GITHUB_EVENT_NAME="workflow_dispatch", MODE=m.EXISTING,
                        BUILD_RUN_ID="9", GITHUB_RUN_ID="12", GITHUB_SHA="b"*40)
        self.run_info.update(status="completed", conclusion="success", event="workflow_dispatch")

    def test_schedule(self):
        m.main("preflight", self.env)
        for line in ("tag=27.01", "build=true", "publish=true", "build_sha="+self.sha):
            self.assertIn(line, Path("output").read_text().splitlines())

    def test_eastern_boundary(self):
        self.run_info["created_at"] = "2027-02-01T04:59:59Z"
        self.assertEqual(m.decide(self.env)[0]["tag"], "27.01")
        self.run_info["created_at"] = "2027-07-01T04:00:00Z"
        self.names[2] = "27.07.md"
        self.assertEqual(m.decide(self.env)[0]["tag"], "27.07")

    def test_unapproved_schedule(self):
        for data in (b"", b" \r\n", b"\xef\xbb\xbf  "):
            self.data = data
            self.assertEqual(m.decide(self.env)[0]["build"], "false")
        self.names[1] = "missing"
        m.main("preflight", self.env)
        self.assertIn("publish=false", Path("output").read_text())
        self.assertIn("Skipped", Path("summary").read_text())

    def test_errors_are_not_absence(self):
        self.data = b"\xff"
        with self.assertRaises(UnicodeDecodeError):
            m.decide(self.env)
        with patch.object(m, "api", side_effect=subprocess.CalledProcessError(1, "gh")):
            with self.assertRaises(subprocess.CalledProcessError):
                m.approved_notes(self.sha, "27.01")
        with patch.object(m, "api", side_effect=[
                {"tree": {"sha": "0"}}, {"truncated": True, "tree": []}]):
            with self.assertRaises(ValueError):
                m.approved_notes(self.sha, "27.01")

    def test_existing_release(self):
        self.releases.append(dict(tag_name="27.01"))
        self.assertEqual(m.decide(self.env)[0]["build"], "false")
        self.existing()
        with self.assertRaises(ValueError):
            m.decide(self.env)

    def test_existing_build(self):
        self.existing()
        plan, notes, _ = m.decide(self.env)
        self.assertEqual(plan["build_sha"], self.sha)
        self.assertEqual(plan["build"], "false")
        self.assertEqual(notes, self.data)
        self.names[2] = "27.02.md"
        with self.assertRaises(ValueError):
            m.decide(self.env)

    def test_bad_runs(self):
        self.existing()
        for change in [dict(status="in_progress"), dict(conclusion="failure"),
                       dict(head_branch="other"), dict(workflow_id=3), dict(id=10),
                       dict(head_repository=dict(full_name="fork/repo")), dict(event="push")]:
            with patch.dict(self.run_info, change), self.assertRaises(ValueError):
                m.decide(self.env)
        for key, value in [("GITHUB_REF","refs/tags/master"), ("BUILD_RUN_ID", "9; bad"),
                           ("MODE", m.RELEASE), ("BUILD_RUN_ID", "")]:
            with patch.dict(self.env, {key: value}), self.assertRaises(ValueError):
                m.decide(self.env)

    def test_tag_mismatch(self):
        self.refs.append(dict(ref="refs/tags/27.01", object=dict(type="commit", sha="b"*40)))
        with self.assertRaises(ValueError):
            m.decide(self.env)

    def test_manual_modes(self):
        self.env.update(GITHUB_EVENT_NAME="workflow_dispatch", MODE=m.BUILD)
        self.data = b""
        self.assertEqual(m.decide(self.env)[0]["publish"], "false")
        self.assertFalse(any(p.startswith("git/") for p in self.calls))
        self.env.update(MODE=m.RELEASE)
        with self.assertRaises(ValueError):
            m.decide(self.env)
        self.data = b"Approved"
        self.assertEqual(m.decide(self.env)[0]["publish"], "true")

    def test_missing_assets(self):
        plan, notes, _ = m.decide(self.env)
        with self.assertRaises(ValueError):
            m.publish(plan, notes, False)
        self.assertNotIn("git/refs", self.calls)

    def test_publish(self):
        for stable in (False, True):
            if stable:
                self.existing()
            self.env.update(EXPECTED_BUILD_SHA=self.sha, EXPECTED_TAG="27.01",
                            EXPECTED_RUN_ID="9", STABLE="true")
            for folder, suffix in m.PACKAGES.items():
                path = Path("artifacts", folder, "Oldassity-" + suffix)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(suffix.encode())
            with patch.object(m.subprocess, "run") as run:
                m.main("publish", self.env)
                args = run.call_args.args[0]
                self.assertEqual(args[:4], ["gh", "release", "create", "27.01"])
                self.assertIn("--latest" if stable else "--prerelease", args)
                self.assertIn("--notes-file", args)
                self.assertEqual(Path("release-notes.md").read_bytes(), self.data)
                self.assertEqual(len(Path("SHA256SUMS").read_text().splitlines()), 4)
            subprocess.run(["sha256sum", "--check", "--quiet", "SHA256SUMS"], check=True)

    def test_mismatched_preflight(self):
        self.env.update(EXPECTED_TAG="27.02")
        with self.assertRaises(ValueError):
            m.main("publish", self.env)


if __name__ == "__main__":
    unittest.main()
