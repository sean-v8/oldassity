# Monthly releases

The version is the build run’s creation month in America/New_York, formatted
as `YY.MM`. The scheduled run starts at midnight on the first of each month
Eastern time, subject to GitHub scheduling delays. It publishes a prerelease.
Both packaging jobs pass the preflight tag to CMake as `OLDASSITY_RELEASE_TAG`.
Build-only artifacts keep this version if published later. Local builds show
`YY.MM-dev-YYYYMMDD` using the CMake configuration date. Reconfigure with
`-UOLDASSITY_RELEASE_TAG` to return a release build directory to development.
The project and module compatibility version is separate from the monthly tag.

1. Review changes since the last published tag. Run `git log --reverse --oneline
   LAST_TAG..master`, substituting the actual tag, and inspect the user-visible
   changes. Cover changes since that tag even if a month was skipped.
2. Check the packages with **Actions → Monthly release → Run workflow →
   Build only** on master. This does not require release notes.
3. Review the complete notes. A nonempty UTF-8 Markdown file in
   `.github/release-notes/YY.MM.md` committed to master is approval.
   Keep unapproved drafts and placeholders outside this directory. Only
   merge reviewed changes to it. The workflow cannot determine who reviewed a file.
4. Push the approved commit before the scheduled run, or choose **Build and
   publish** on master during that same month. Committing notes after a skipped
   run does not trigger a release on its own.
5. Alternatively, **Publish an existing successful build** takes a run ID
   from this workflow. Its commit must be on master and must already contain
   approved notes for its original build month. If approval came later, use
   **Build and publish**. Expired or incomplete artifacts require a fresh build.
6. Select **stable** only on a manual publish operation to designate Latest.
   Existing releases are never overwritten. A tag for another commit blocks
   publication. If publication fails, inspect the tag, draft and artifacts
   before retrying. Keep tags protected against edits.

Release assets are `Oldassity-YY.MM-` followed by `Linux-x86_64.AppImage`,
`Windows-x86_64.zip`, `macOS-arm64.dmg`, or `macOS-x86_64.dmg`, plus
`SHA256SUMS`. Check all four with `sha256sum -c SHA256SUMS`. Launch each
package on its intended platform and verify opening, playback and export.

Run `python3 -B .github/scripts/test_monthly_release.py` on Linux with Python
3.11 or later and `actionlint .github/workflows/monthly-release.yml` after
workflow changes. Publishing uses the built-in GitHub token. Only the
publish job requests write access to repository contents.
