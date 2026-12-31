"""Approval and publication for the monthly workflow. Only publish may write."""
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from datetime import datetime
from zoneinfo import ZoneInfo

BUILD = "Build only"
RELEASE = "Build and publish"
EXISTING = "Publish an existing successful build"
PACKAGES = {
    "oldassity-linux-x86_64": "Linux-x86_64.AppImage",
    "Oldassity-Windows-x86_64": "Windows-x86_64.zip",
    "Oldassity-macOS-arm64": "macOS-arm64.dmg",
    "Oldassity-macOS-x86_64": "macOS-x86_64.dmg",
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def api(path, *args):
    return json.loads(subprocess.check_output(
        ["gh", "api", f"repos/{os.environ['GH_REPO']}/{path}", *args]))


def pages(path):
    # A failed request (including a 404) must never count as an empty list.
    result = api(path, "--paginate", "--slurp")
    require(isinstance(result, list) and result and
            all(isinstance(p, list) for p in result), "Invalid API listing")
    return (item for page in result for item in page)


def approved_notes(sha, tag):
    # A successful, complete directory listing can prove absence. A failed
    # Contents API request cannot. Never follow a symlink to a different file.
    tree = api(f"git/commits/{sha}")["tree"]["sha"]
    for name in (".github", "release-notes", f"{tag}.md"):
        listing = api(f"git/trees/{tree}")
        require(listing["truncated"] is False, "Truncated Git tree")
        entry = next((e for e in listing["tree"] if e["path"] == name), None)
        if entry is None:
            return None
        tree = entry["sha"]
        if name.endswith(".md"):
            require(entry["type"] == "blob" and entry["mode"] in ("100644", "100755"),
                    "Release notes must be a regular file")
            blob = api(f"git/blobs/{tree}")
            require(blob["encoding"] == "base64", "Unexpected blob encoding")
            data = base64.b64decode("".join(blob["content"].split()), validate=True)
            require(len(data) == blob["size"], "Incomplete release notes")
            return data if data.decode("utf-8-sig").strip() else None
        require(entry["type"] == "tree", "Invalid release notes directory")


def check_tag(tag, sha):
    ref = f"refs/tags/{tag}"
    match = next((r for r in pages(f"git/matching-refs/tags/{tag}")
                  if r["ref"] == ref), None)
    if not match:
        return False
    obj = match["object"]
    while obj["type"] == "tag":
        obj = api("git/tags/" + obj["sha"])["object"]
    require(obj["type"] == "commit" and obj["sha"] == sha,
            f"Tag {tag} does not point to {sha}")
    return True


def decide(env):
    scheduled = env["GITHUB_EVENT_NAME"] == "schedule"
    mode = RELEASE if scheduled else env["MODE"]
    require(mode in (BUILD, RELEASE, EXISTING), "Choose a release mode")
    existing = mode == EXISTING
    publishing = mode != BUILD
    require(bool(env["BUILD_RUN_ID"]) == existing,
            "Supply a build run ID only when publishing an existing build")
    require(publishing or env["STABLE"] != "true", "Build only cannot set Latest")
    if publishing:
        require(env["GITHUB_REF"] == "refs/heads/master" and
                env["DEFAULT_BRANCH"] == "master", "Publish from master only")
    run_id = env["BUILD_RUN_ID"] if existing else env["GITHUB_RUN_ID"]
    require(re.fullmatch("[1-9][0-9]*", run_id), "Invalid build run ID")
    run = api("actions/runs/" + run_id)
    workflow = api("actions/workflows/monthly-release.yml")
    require(str(run["id"]) == run_id and run["workflow_id"] == workflow["id"]
            and run["repository"]["full_name"] == env["GH_REPO"]
            and run["head_repository"]["full_name"] == env["GH_REPO"]
            and run["event"] in ("schedule", "workflow_dispatch"),
            "Unexpected build workflow, event or repository")
    sha = run["head_sha"]
    require(re.fullmatch("[0-9a-f]{40}", sha), "Invalid build SHA")
    if existing:
        require(run["status"] == "completed" and run["conclusion"] == "success",
                "The selected build must have succeeded")
    else:
        require(sha == env["GITHUB_SHA"], "Unexpected workflow SHA")
    if publishing:
        require(run["head_branch"] == "master", "Select a master build")
        # Fail closed on history replacement. Ordinary advances are fine.
        comparison = api(f"compare/{sha}...master?per_page=1")
        require(comparison["merge_base_commit"]["sha"] == sha,
                "Source commit is no longer on master")
    # The creation time survives job delays, retries and later promotion.
    created = datetime.fromisoformat(run["created_at"].replace("Z", "+00:00"))
    require(created.tzinfo is not None, "Missing run timezone")
    tag = created.astimezone(ZoneInfo("America/New_York")).strftime("%y.%m")
    plan = dict(tag=tag, build_sha=sha, run_id=run_id,
                build=str(not existing).lower(), publish=str(publishing).lower())
    notes = None
    if publishing:
        if any(r["tag_name"] == tag for r in pages("releases?per_page=100")):
            reason = f"Release {tag} already exists."
        else:
            check_tag(tag, sha)
            notes = approved_notes(sha, tag)
            reason = f"Missing or empty .github/release-notes/{tag}.md at {sha}."
        if not notes:
            require(scheduled, reason)
            plan.update(build="false", publish="false")
            return plan, None, "Skipped. " + reason
    return plan, notes, f"{mode} · {tag} · {sha} · build run {run_id}"


def publish(plan, notes, stable):
    tag, sha = plan["tag"], plan["build_sha"]
    require(notes and plan["publish"] == "true", "Approval required")
    assets = []
    sums = []
    for folder, suffix in PACKAGES.items():
        directory = Path("artifacts", folder)
        source = directory / f"Oldassity-{suffix}"
        require(not directory.is_symlink() and not source.is_symlink()
                and source.is_file() and source.stat().st_size
                and list(directory.iterdir()) == [source],
                f"Missing or ambiguous package {source}")
        name = f"Oldassity-{tag}-{suffix}"
        shutil.move(source, name)
        with open(name, "rb") as stream:
            sums.append(hashlib.file_digest(stream, "sha256").hexdigest() + "  " + name + "\n")
        assets.append(name)
    Path("SHA256SUMS").write_text("".join(sums), encoding="utf-8")
    Path("release-notes.md").write_bytes(notes)
    if not check_tag(tag, sha):
        api("git/refs", "-f", f"ref=refs/tags/{tag}", "-f", "sha=" + sha)
    require(check_tag(tag, sha), "Could not verify the release tag")
    flags = ["--latest"] if stable else ["--prerelease", "--latest=false"]
    subprocess.run(["gh", "release", "create", tag, *assets, "SHA256SUMS",
                    "--verify-tag", "--title", f"Oldassity {tag}",
                    "--notes-file", "release-notes.md", *flags], check=True)


def main(stage, env):
    plan, notes, message = decide(env)
    print(message)
    with open(env["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
        print(message, file=summary)
    if stage == "preflight":
        with open(env["GITHUB_OUTPUT"], "a", encoding="utf-8") as outputs:
            for key, value in plan.items():
                print(f"{key}={value}", file=outputs)
    else:
        require(stage == "publish", "Invalid stage")
        for key in ("tag", "build_sha", "run_id"):
            require(plan[key] == env["EXPECTED_" + key.upper()], "Preflight changed")
        if plan["publish"] == "true":
            publish(plan, notes, env["GITHUB_EVENT_NAME"] == "workflow_dispatch"
                    and env["STABLE"] == "true")


if __name__ == "__main__":
    main(sys.argv[1], os.environ)
