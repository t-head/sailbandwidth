# Contribution workflows

## Automatic review requests

| Area | Maintainer | Backup | Scope |
| --- | --- | --- | --- |
| Main | wensuyang | honglei-lu | All workflow YAML, contribution checks, benchmark logic, mixed changes and other paths |
| Tests | guanqi808 | xuyinxin-xyx | Test cases, runner scripts and lists only |

The [routing policy](workflows/scripts/review_routing.py) checks every path and both sides of a rename. One main path selects main review for the entire PR, including PRs by test owners. Test paths include named test cases under `tests/`, `casecmd.list`, test runners and `run_*_test.sh`. Test owners also review each other's test documentation, setup and report changes. This exception includes nightly result validation, reporting, cache, handoff, installation and smoke infrastructure. Unknown support scripts default to main review.

- [Routing](workflows/review-routing.yml) fills empty assignments with the author on open, reopen or removal. Explicit assignments stay in place. The main maintainer or backup covers an unavailable author. For authors on the additional approval list, the main maintainer takes the assignment.
- Request only the selected maintainer, or the backup if the maintainer is the author. Preserve manual requests. When the area changes, withdraw only pending requests from the other area whose GitHub event history confirms automatic assignment. Fill draft assignments immediately. Defer reviewer requests until ready and retry missing requests on pushes.

## Approval

| Change | Who can approve without being the author |
| --- | --- |
| Any PR, including mixed changes | Main maintainer or backup, or anyone on the additional list below |
| Tests only | Any of the above or the test maintainer or backup |

The following accounts can approve any PR without automatic assignment or invitation — honganlxh, lishusen2026.

One eligible approval on the current head is sufficient. To extend approval without changing invitations, update `EXTRA_APPROVERS` and the list above. Clear active change requests from eligible reviewers. Use a distinct head commit for each open PR because commit statuses are shared by SHA.

- The first Copilot review covers the PR. Subsequent reviews should only report findings introduced or worsened since the preceding reviewed head. Verify the actual fix for each High or Blocker finding and resolve its thread. A confirmed High finding cannot be waived.

## Checks

```text
Open / push / ready / reopen
  ├─ PR Metadata (also on title or body edits)
  ├─ Secret scan + commit and DCO checks
  │    └─ Ready PR → AI review → human review → current approvals and metadata
  │         └─ PPU build and tests → sailbandwidth Tests Gate
  └─ Module Review ← review notifications and manual refresh
```

- [PR Metadata](workflows/pull-request-check.yml) validates the live title, body and primary issue against the single commit even on reruns. It also runs the regression tests. The commit's `Refs` or `Closes` line must also appear under **Related issue** with the same intent and an open issue in this repository. Other related issues are allowed.
- [Check-in](workflows/pr-test-ppu.yml) defers AI and hardware work for drafts. Converting a ready PR to draft cancels its running check-in. Draft reruns and text edits use separate concurrency groups and cannot supply the required hardware check. Editing a title or description alone never restarts hardware. Before allocating hardware, check-in verifies the current head, Copilot review, owner approvals, unresolved High threads and live metadata.
- **Module Review** is a commit status published from trusted default-branch code. A [notification](workflows/review-event.yml) refreshes status only. Match the originating PR by repository, source branch and SHA, independently of the run title. The gate reads GitHub again on review changes. It checks all comments and replies in unresolved threads for markers starting with `[High]` or `[Blocker]`, optionally prefixed by `Required:`. Reviewers verify the substance of fixes, including findings without these markers.

## Recovery and rollout

1. After resolving a thread, or if an invitation or status is stale, run `gh workflow run review-routing.yml --repo t-head/sailbandwidth --ref main -f number=NUMBER`. Replace `NUMBER` with the PR number. This refreshes invitations and status without running hardware. Event and scheduled runs share one repository queue to serialize writes for shared commits. Twice an hour, recheck all tracked open heads without sending invitations. Check the current list of open PRs again before success, including for backports.
   Initial PR and fork lookups get up to three attempts. If a lookup fails, the workflow tries to invalidate the previous verdict on the verified head. A failed status write does not interrupt the remaining lookup attempts.
2. If a review wait times out or metadata was corrected after the final check, rerun the failed check-in jobs for the current revision. Changing the base branch starts a new check-in. Request fresh Copilot and human reviews after the last base change, even if the head commit is unchanged. Reviews from the same second as the change do not establish freshness.
3. Use the same policy for `main` and every `release/*` branch. Routing starts on the default branch. Backport the check-in, review notification, metadata workflow and supporting files to older release lines before requiring their checks. Confirm the check names on a ready PR for each branch.
4. Administrators must allow only Squash and merge and require **PR Metadata**, **Module Review** and **sailbandwidth Tests Gate** alongside existing organization checks. Require one approval, dismiss stale approvals, require last-push approval and enable Copilot review on new pushes. Workflow files alone do not enable repository settings.
