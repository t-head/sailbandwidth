# Contribution workflows

## Automatic review requests

| Area | Maintainer | Backup | Scope |
| --- | --- | --- | --- |
| Main | wensuyang | honglei-lu | All workflow YAML, contribution checks, benchmark logic, mixed changes and other paths |
| Tests | guanqi808 | xuyinxin-xyx | Test cases, runner scripts and lists only |

The [routing policy](workflows/scripts/review_routing.py) checks every path and both sides of a rename. One main path selects main review for the entire PR, including PRs by test owners. Test paths include named test cases under `tests/`, `casecmd.list`, test runners and `run_*_test.sh`. Test owners also review each other's test documentation, setup and report changes. This exception includes nightly result validation, reporting, cache, handoff, installation and smoke infrastructure. Unknown support scripts default to main review.

- [Routing](workflows/review-routing.yml) fills empty assignments with the author on open, reopen or removal. Explicit assignments stay in place. The main maintainer or backup covers an unavailable author. For authors on the additional approval list, the main maintainer takes the assignment.
- Request only the selected maintainer, or the backup if the maintainer is the author. Manual removal does not trigger a new invitation. A manual request to any eligible approver is respected on later pushes. When the area changes, withdraw only pending requests from the other area whose GitHub event history confirms automatic assignment. Fill draft assignments immediately. Defer reviewer requests until ready and retry missing requests on pushes.

## Approval

| Change | Who can approve without being the author |
| --- | --- |
| Any PR, including mixed changes | Main maintainer or backup, or anyone on the additional list below |
| Tests only | Any of the above or the test maintainer or backup |

The following accounts can approve any PR without automatic assignment or invitation — honganlxh, lishusen2026.

One eligible approval on the current head is sufficient. To extend approval without changing invitations, update `EXTRA_APPROVERS` and the list above. Clear active change requests from eligible reviewers. Use a distinct head commit for each open PR because commit statuses are shared by SHA.

Review the full PR first, then review the changes since the last reviewed head. In each unresolved inline thread, the author must reply after the latest human feedback from a repository owner, organization member, collaborator or configured reviewer. Follow-ups and edits count, including on outdated lines and bot-started threads. Editing an earlier reply does not count. Resolved threads, comments from other outside users, review summaries and AI-only feedback do not require a reply.

Module Review evaluates human approvals, formal change requests and required replies. Maintainers check the current Copilot review and verify fixes under the [review rules](copilot-instructions.md). The automated merge status does not depend on Copilot notifications or severity labels.

Hardware checks load the current default-branch policy in a separate checkout, including on manual and partial retries. Keep metadata validation and the code under test on the PR revision. Only the initial rollout PR (#86) can use its own policy while the file is absent from the default branch. A checkout failure stops verification.

## Checks

```text
Open / push / ready / reopen
  ├─ PR Metadata (also on title or body edits)
  ├─ Secret scan + commit and DCO checks
  │    └─ Ready PR → AI review → human review → live metadata → approval before each allocation
  │         └─ PPU build and tests → sailbandwidth Tests Gate
  └─ Module Review ← PR events, completed check-ins and manual refresh
```

- [PR Metadata](workflows/pull-request-check.yml) validates the live title, body and primary issue against the single commit even on reruns. It also runs the regression tests. The commit's `Refs` or `Closes` line must also appear under **Related issue** with the same intent and an open issue in this repository. Other related issues are allowed.
- [Check-in](workflows/pr-test-ppu.yml) defers AI and hardware work for drafts. Converting to draft cancels ready work without repeating the secret scan or DCO check. Editing the title or body runs PR Metadata only. It cannot start or cancel a check-in or replace the required Tests Gate suite. Each PR hardware job checks the latest policy and the live approval before allocating a PPU. A missing approval fails that job. There is no automatic restart.
- Every target branch change puts Module Review on hold. The routing workflow records the head SHA from the change event in an Actions comment keyed to that change. Leave the comment in place. Metadata edits, reopening, new approvals and rerunning existing jobs cannot clear the hold on the same head.
- Rebase onto the new target or amend the single commit, verify that the SHA changed, and push with an explicit lease. The normal synchronize event starts check-in for the new head. Obtain a fresh approval. Drafts wait for Ready before hardware tests. Each subsequent target change requires another new head.
- **Module Review** reads current reviews and replies on PR lifecycle and reviewer request changes and when a PR check-in finishes, including retries. The completion handler uses the default branch and does not modify invitations. Changes to the main policy refresh open PRs. Closing a PR or moving its head refreshes a remaining PR on the old commit.
- There is no direct review or inline comment workflow. This avoids Copilot-triggered approval requests. A new comment, approval, dismissal or resolution alone does not guarantee an immediate refresh. Check the live discussion before merging and refresh manually if CI has already finished.

## Recovery and rollout

1. If an early approval came from outside the required area, obtain an eligible approval and select **Re-run failed jobs**. Use the same action after a hardware failure. A retry cannot replace a new push after a target change. If the target-change record is missing, rerun the routing job that handled that change. Unrelated pushes to the same target do not invalidate PR metadata.
2. To refresh Module Review after a standalone review or reply, run `gh workflow run review-routing.yml --repo t-head/sailbandwidth --ref main -f number=NUMBER` with the open PR number. This reads current reviews and replies without reassigning reviewers or starting hardware.
3. Leave **Require conversation resolution before merging** unchecked because it would require every thread to be resolved. Keep one required approval, stale approval dismissal, last-push approval, automatic Copilot reviews on new pushes and squash-only merges.
4. Require **PR Metadata**, **Module Review** and **sailbandwidth Tests Gate** alongside organization checks. Verify each check appears on a ready PR first. Backport the workflows and scripts to older release branches before extending the same required checks to `release/*`.
