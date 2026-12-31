#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# See LICENSE for license information

import contextlib
import io
import json
from pathlib import Path
import subprocess
import unittest
from unittest import mock

import check_commit_message as commit
import check_pull_request as pr
import review_routing as routing


class RoutingTests(unittest.TestCase):
    def setUp(self):
        resolved = mock.patch.object(routing, "resolved_threads", return_value=set())
        self.resolved = resolved.start()
        self.addCleanup(resolved.stop)
        self.pr = {"number": 7, "state": "open", "user": {"id": 99}, "draft": False,
                   "head": {"sha": "new"}, "base": {"sha": "base", "ref": "main"},
                   "requested_reviewers": [], "changed_files": 1}
        self.extra = next(iter(routing.EXTRA_APPROVERS.values()))
        self.bot = self.vote(175728472, "COMMENTED")
        self.bot["user"].update(type="Bot", login="copilot-pull-request-reviewer[bot]")

    @staticmethod
    def vote(uid, state="APPROVED", sha="new"):
        return {"user": {"id": uid, "type": "User"}, "state": state, "commit_id": sha}

    def test_author_assignment_and_preserve_manual_choice(self):
        item = {"state": "open", "user": {"login": "author", "id": 99}, "assignees": []}
        assigned = dict(item, assignees=[{"login": "other"}])
        with mock.patch.object(routing, "api", side_effect=[item, assigned]) as api:
            routing.assign(7)
            api.assert_called_with("issues/7/assignees", "-f", "assignees[]=author")
        for current in (assigned, {"state": "closed"}):
            with mock.patch.object(routing, "api", return_value=current) as api:
                routing.assign(7)
                api.assert_called_once_with("issues/7")

    def test_assignment_fallback_and_approval_only_exclusion(self):
        self.assertEqual(routing.EXTRA_APPROVERS["honganlxh"], 335730053)
        self.assertTrue(set(routing.EXTRA_APPROVERS.values()).isdisjoint(
            uid for pair in routing.OWNERS.values() for _, uid in pair))
        for uid in (99, *routing.EXTRA_APPROVERS.values()):
            item = {"state": "open", "user": {"login": "author", "id": uid}, "assignees": []}
            assigned = dict(item, assignees=[{"login": "wensuyang"}])
            replies = [item, assigned] if uid in routing.EXTRA_APPROVERS.values() else [item, item, assigned]
            with mock.patch.object(routing, "api", side_effect=replies) as api:
                routing.assign(7)
                api.assert_called_with("issues/7/assignees", "-f", "assignees[]=wensuyang")

    def test_workflow_and_main_paths_override_test_paths(self):
        case = routing.SCRIPTS + "casecmd.list"
        for author in (99, *routing.TEST_OWNERS):
            self.pr["user"]["id"] = author
            for path in ("src/testcase.cpp", ".github/workflows/pr-test-ppu.yml",
                         ".github/workflows/review-routing.yml", routing.SCRIPTS + "test_check_in.py",
                         routing.SCRIPTS + "check_commit_message.py", routing.SCRIPTS + "build.sh"):
                for files in ([{"filename": path}], [{"filename": path}, {"filename": case}],
                              [{"filename": case, "previous_filename": path}],
                              [{"filename": path, "previous_filename": case}]):
                    self.pr["changed_files"] = len(files)
                    area = routing.review_area(files, self.pr)
                    self.assertEqual(area, "main")
                    self.assertEqual(routing.decisions(self.pr, area, [])[0], ["wensuyang"])
        with self.assertRaises(ValueError):
            routing.review_area([], self.pr)

    def test_test_only_and_test_owner_submissions(self):
        paths = ("tests/nightly/cases.py", routing.SCRIPTS + "run_common_test.sh",
                 routing.SCRIPTS + "casecmd.list")
        self.pr["changed_files"] = len(paths)
        files = [{"filename": path} for path in paths]
        self.assertEqual(routing.review_area(files, self.pr), "ci")
        with self.assertRaises(ValueError):
            routing.review_area(files[:-1], self.pr)
        self.pr["changed_files"] = 1
        support = [{"filename": routing.SCRIPTS + "display-test-summary.py"}]
        self.assertEqual(routing.review_area(support, self.pr), "main")
        for uid, expected in ((340459893, "xuyinxin-xyx"), (333302477, "guanqi808")):
            self.pr["user"]["id"] = uid
            self.assertEqual(routing.review_area(support, self.pr), "ci")
            self.assertEqual(routing.decisions(self.pr, "ci", [])[0], [expected])

    def test_support_scripts_are_not_blanket_test_paths(self):
        for uid in (99, *routing.TEST_OWNERS):
            self.pr["user"]["id"] = uid
            for path in ("tests/nightly/daily_handoff.py", "tests/nightly/install_hpn_sdk.sh",
                         "tests/nightly/performance.py", "tests/nightly/build_cache.py",
                         "tests/nightly/smoke_ci.sh", "tests/nightly/report.py"):
                files = [{"filename": path}]
                area = routing.review_area(files, self.pr)
                self.assertEqual(area, "ci" if uid in routing.TEST_OWNERS else "main")
                if uid == 99:
                    vote = self.vote(routing.OWNERS["ci"][0][1])
                    self.assertIn("main approval", routing.decisions(self.pr, area, [self.bot, vote])[1])
            self.assertFalse(routing.test_path("tests/nightly/new_helper.py", uid))
            self.assertTrue(routing.test_path("tests/nightly/test_nightly.py", uid))

    def test_invite_owners_when_ready_and_skip_author(self):
        for area, owner, backup in (("main", "wensuyang", "honglei-lu"), ("ci", "guanqi808", "xuyinxin-xyx")):
            for uid, expected in ((99, owner), (routing.OWNERS[area][0][1], backup),
                                  (routing.OWNERS[area][1][1], owner), (self.extra, owner)):
                self.pr["user"]["id"] = uid
                invite, missing = routing.decisions(self.pr, area, [])
                self.assertEqual(invite, [expected])
                self.assertNotIn("ready for review", missing)

    def test_current_workflow_pr_only_requests_main_review(self):
        self.pr["user"]["id"] = 333277982
        self.pr["changed_files"] = 2
        files = [{"filename": ".github/workflows/pr-test-ppu.yml"}, {"filename": "CONTRIBUTING.md"}]
        area = routing.review_area(files, self.pr)
        self.assertEqual(routing.decisions(self.pr, area, [])[0], ["honglei-lu"])
        self.pr["requested_reviewers"] = [{"id": 340104201}, {"id": 88}]
        self.assertEqual(routing.decisions(self.pr, area, [])[0], [])

    def test_one_full_approval_suffices_and_test_approval_is_limited(self):
        for uid in (333277982, 335730053, 340104201, 340101345):
            votes = [self.bot, self.vote(uid)]
            for area in ("main", "ci"):
                self.assertEqual(routing.decisions(self.pr, area, votes), ([], []))
        for uid in (340459893, 333302477):
            votes = [self.bot, self.vote(uid)]
            self.assertEqual(routing.decisions(self.pr, "ci", votes), ([], []))
            self.assertIn("main approval", routing.decisions(self.pr, "main", votes)[1])

    def test_no_self_approval_or_extra_invitations(self):
        for uid in routing.FULL_APPROVERS | routing.TEST_OWNERS:
            self.pr["user"]["id"] = uid
            for area in ("main", "ci"):
                invite, missing = routing.decisions(self.pr, area, [self.bot, self.vote(uid)])
                self.assertIn(f"{area} approval", missing)
                self.assertTrue(set(invite).isdisjoint(routing.EXTRA_APPROVERS))

    def test_module_approval_is_independent_of_bot_activity(self):
        approval = self.vote(self.extra)
        for reviews in ([approval], [approval, self.bot], [approval, dict(self.bot, state="CHANGES_REQUESTED")]):
            self.assertEqual(routing.decisions(self.pr, "main", reviews), ([], []))
        self.assertIn("main approval", routing.decisions(self.pr, "main", [dict(self.bot, state="APPROVED")])[1])

    def test_recheck_latest_head_and_verdict(self):
        uid = routing.OWNERS["main"][0][1]
        for votes in ([self.vote(88)], [self.vote(uid, sha="old")],
                      [self.vote(uid), self.vote(uid, "DISMISSED")],
                      [self.vote(uid), self.vote(uid, "CHANGES_REQUESTED")]):
            self.assertTrue(routing.decisions(self.pr, "main", [self.bot, *votes])[1])
        votes = [self.bot, self.vote(uid), self.vote(uid, "COMMENTED")]
        self.assertEqual(routing.decisions(self.pr, "main", votes), ([], []))
        self.bot["commit_id"] = "old"
        self.assertEqual(routing.decisions(self.pr, "main", votes), ([], []))
        self.pr["user"]["id"] = uid
        self.assertIn("main approval", routing.decisions(self.pr, "main", votes)[1])

    def test_reinvite_after_push_and_do_not_repeat_current_request(self):
        uid = routing.OWNERS["main"][0][1]
        for head, expected in (("old", ["wensuyang"]), ("new", [])):
            vote = self.vote(uid, "COMMENTED", head)
            self.assertEqual(routing.decisions(self.pr, "main", [vote])[0], expected)

    @staticmethod
    def comment(cid, user=101, *, parent=None, kind="User", body="Please check"):
        return {"id": cid, "author_association": "COLLABORATOR", "in_reply_to_id": parent, "created_at": "2026-01-01T00:00:00Z",
                "user": {"type": kind, "id": user}, "body": body}

    def test_human_followups_in_bot_threads_need_the_author(self):
        bot = self.comment(1, 175728472, kind="Bot")
        question = self.comment(2, parent=1)
        reply = self.comment(3, 99, parent=1)
        followup = self.comment(4, parent=1)
        self.assertEqual(routing.unanswered_comments([bot], 99, 7), [])
        self.assertEqual(routing.unanswered_comments([question, bot], 99, 7), [2])
        self.assertEqual(routing.unanswered_comments([reply, question, bot], 99, 7), [])
        self.assertEqual(routing.unanswered_comments([bot, question, reply, followup], 99, 7), [4])

    def test_human_edit_requires_a_new_author_reply(self):
        feedback = dict(self.comment(10), updated_at="2026-01-01T00:00:02Z")
        reply = dict(self.comment(11, 99, parent=10), created_at="2026-01-01T00:00:01Z",
                     updated_at="2026-01-01T00:00:04Z")
        self.assertEqual(routing.unanswered_comments([feedback, reply], 99, 7), [10])
        tied = dict(self.comment(12, 99, parent=10), created_at=feedback["updated_at"])
        self.assertEqual(routing.unanswered_comments([tied, feedback, reply], 99, 7), [10])
        later = dict(self.comment(13, 99, parent=10), created_at="2026-01-01T00:00:03Z")
        self.assertEqual(routing.unanswered_comments([later, feedback, reply], 99, 7), [])

    def test_bot_edit_does_not_reopen_a_human_thread(self):
        human = self.comment(1)
        bot = dict(self.comment(2, 175728472, parent=1, kind="Bot"), updated_at="2026-01-01T00:01:00Z")
        reply = self.comment(3, 99, parent=1)
        self.assertEqual(routing.unanswered_comments([bot, reply, human], 99, 7), [])

    def test_no_cross_thread_credit_or_credit_for_bot_replies(self):
        human = dict(self.comment(10), position=None)
        comments = [human, self.comment(11, 99), self.comment(12, 99, parent=10, body="  "),
                    self.comment(13, 175728472, kind="Bot", parent=10)]
        self.assertEqual(routing.unanswered_comments(comments, 99, 7), [10])
        comments += [self.comment(14, 102, parent=10), self.comment(15, 103)]
        self.assertEqual(routing.unanswered_comments(comments, 99, 7), [14, 15])
        comments.append(self.comment(16, 99, parent=10))
        self.assertEqual(routing.unanswered_comments(comments, 99, 7), [15])

    @mock.patch.object(routing, "api")
    def test_author_reply_on_later_page(self, api):
        api.side_effect = [[self.comment(1)] * 100, [self.comment(2, 99, parent=1)]]
        self.assertEqual(routing.unanswered_comments(routing.pages("pulls/7/comments"), 99, 7), [])
        api.assert_called_with("pulls/7/comments?per_page=100&page=2")
        self.resolved.assert_not_called()

    def test_external_comments_and_edits_do_not_block(self):
        for association in ("NONE", "CONTRIBUTOR", "FIRST_TIMER", "FIRST_TIME_CONTRIBUTOR"):
            outsider = dict(self.comment(1), author_association=association, updated_at="2026-01-02T00:00:00Z")
            self.assertEqual(routing.unanswered_comments([outsider], 99, 7), [])
        self.resolved.assert_not_called()

    def test_resolved_closing_remark_and_reopened_thread(self):
        comments = [self.comment(1), self.comment(2, 99, parent=1),
                    self.comment(3, parent=1, body="LGTM"), self.comment(4)]
        self.resolved.return_value = {1}
        self.assertEqual(routing.unanswered_comments(comments, 99, 7), [4])
        self.resolved.assert_called_once_with(7)
        self.resolved.return_value = set()
        self.assertEqual(routing.unanswered_comments(comments, 99, 7), [3, 4])

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_module_review_tracks_new_deleted_and_restored_replies(self, api, pages, publish):
        self.pr["html_url"] = "https://github.com/example/project/pull/7"
        api.return_value = self.pr
        human = self.comment(1)
        reply = self.comment(2, 99, parent=1, body="Fixed in this revision")
        bot = self.comment(3, 175728472, kind="Bot", body="- [High] example")
        for comments, expected in (([bot], "success"), ([human], "pending"), ([human, reply], "success"),
                                   ([human, bot], "pending"), ([human, bot, reply], "success")):
            pages.side_effect = [[{"filename": "src/main.cc"}], [], [self.bot, self.vote(self.extra)],
                                 [self.pr], comments]
            with contextlib.redirect_stdout(io.StringIO()) as output:
                routing.refresh(7, manage_requests=False)
            pages.assert_called_with("pulls/7/comments")
            self.assertEqual(publish.call_args.args[1], expected)
            if expected == "pending":
                self.assertIn("#discussion_r1", output.getvalue())

    def test_configured_private_reviewers_still_require_replies(self):
        for uid in routing.FULL_APPROVERS | routing.TEST_OWNERS:
            feedback = dict(self.comment(1, uid), author_association="NONE")
            self.assertEqual(routing.unanswered_comments([feedback], 99, 7), [1])
            reply = self.comment(2, 99, parent=1)
            self.assertEqual(routing.unanswered_comments([feedback, reply], 99, 7), [])

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_human_thread_lookup_failure_blocks_merge(self, api, pages, publish):
        api.return_value = self.pr
        self.resolved.side_effect = OSError("unavailable")
        pages.side_effect = [[{"filename": "src/main.cc"}], [], [self.vote(self.extra)], [self.pr], [self.comment(8)]]
        with self.assertRaises(OSError):
            routing.refresh(7, manage_requests=False)
        self.assertEqual(publish.call_args.args[:2], ("new", "error"))

    def test_review_output_uses_all_severities_in_order(self):
        instructions = (Path(__file__).resolve().parents[2] / "copilot-instructions.md").read_text()
        self.assertIn("in the sections Blocker, High, Major, and Normal", instructions)
        self.assertIn("Fix confirmed High, Critical and Blocker findings before merging", instructions)

    def test_refresh_after_checkin_does_not_require_review_event_approval(self):
        workflows = Path(__file__).resolve().parents[1]
        routing_yaml = (workflows / "review-routing.yml").read_text()
        header, jobs = routing_yaml.split("\njobs:\n")
        self.assertFalse((workflows / "review-event.yml").exists())
        for path in workflows.glob("*.yml"):
            triggers = path.read_text().split("\njobs:", 1)[0]
            self.assertNotIn("  pull_request_review:", triggers)
            self.assertNotIn("  pull_request_review_comment:", triggers)
        self.assertNotIn("schedule:", header)
        self.assertIn("workflows: [sailbandwidth checkin]", header)
        self.assertIn("types: [completed]", header)
        self.assertIn("types: [opened, reopened, unassigned]", header)
        self.assertIn("review_requested, review_request_removed", header)
        self.assertIn("&& 'status' ||", jobs)
        self.assertIn("github.event.issue.number", jobs)
        self.assertNotIn("actions: write", routing_yaml)
        readonly = jobs.split("\n  refresh-status:\n")[1]
        self.assertIn("github.event.workflow_run.event == 'pull_request'", readonly)
        self.assertIn("module-writer-${{ github.event.workflow_run.head_sha }}", readonly)
        self.assertIn("review_routing.py notify", readonly)
        self.assertNotIn("issues: write", readonly)
        self.assertNotIn("pull-requests: write", readonly)
        self.assertNotIn("review_routing.py assign", readonly)

    def test_plain_edits_only_run_metadata_and_cannot_cancel_checkin(self):
        workflows = Path(__file__).resolve().parents[1]
        checkin = (workflows / "pr-test-ppu.yml").read_text()
        metadata = (workflows / "pull-request-check.yml").read_text()
        self.assertNotIn("edited", checkin)
        self.assertIn("types: [opened, synchronize, reopened, ready_for_review, converted_to_draft]", checkin)
        self.assertNotIn("workflow_call:", checkin)
        for event in ("push", "pull_request"):
            self.assertIn(f"  {event}:\n    branches: [main, 'release/**']", checkin)
        self.assertIn("types: [opened, edited, synchronize, reopened, ready_for_review]", metadata)
        self.assertNotIn("\nconcurrency:", metadata)
        self.assertIn("    concurrency:\n      group: metadata-", metadata)
        self.assertNotIn("pr-test-ppu.yml", metadata)
        self.assertNotIn("retarget:", metadata)
        routes = (workflows / "review-routing.yml").read_text()
        self.assertIn("github.event.action != 'edited' || github.event.changes.base != null", routes)
        self.assertIn("github.event.action == 'edited' && github.event.changes.base != null && 'retarget'", routes)
        self.assertIn("EVENT_HEAD: ${{ github.event.pull_request.head.sha }}", routes)
        self.assertNotIn("actions: read", routes)
        self.assertEqual(checkin.count("human-review.yml@main"), 1)
        self.assertEqual(checkin.count("ai-code-review.yml@main"), 1)

    def test_dispatch_and_released_heads_lock_the_published_commit(self):
        workflow = (Path(__file__).resolve().parents[1] / "review-routing.yml").read_text()
        route, remaining = workflow.split("\n  route:\n")[1].split("\n  released-head:\n")
        self.assertIn("EVENT_HEAD: ${{ github.event.pull_request.head.sha }}", route)
        self.assertIn('pulls/$NUMBER', remaining)
        self.assertIn("group: module-writer-${{ matrix.pr.sha }}", remaining)
        self.assertIn("EVENT_HEAD: ${{ matrix.pr.sha }}", remaining)
        self.assertNotIn("review_routing.py remaining", route)
        released = "${{ github.event.action == 'closed' && github.event.pull_request.head.sha || github.event.before }}"
        self.assertIn("group: module-writer-" + released, remaining)
        self.assertIn("RELEASED_SHA: " + released, remaining)

    def test_policy_changes_refresh_open_heads_without_new_invitations(self):
        routing_yaml = (Path(__file__).resolve().parents[1] / "review-routing.yml").read_text()
        self.assertIn("paths: [.github/workflows/scripts/review_routing.py]", routing_yaml)
        policy = routing_yaml.split("\n  refresh-policy:\n")[1].split("\n  refresh-status:\n")[0]
        self.assertIn("module-writer-${{ matrix.pr.sha }}", policy)
        self.assertIn("review_routing.py status", policy)
        self.assertNotIn("pull-requests: write", policy)

    def test_metadata_runs_regressions_once_and_draft_conversion_skips_scans(self):
        workflows = Path(__file__).resolve().parents[1]
        checkin = (workflows / "pr-test-ppu.yml").read_text()
        metadata = (workflows / "pull-request-check.yml").read_text()
        self.assertEqual(metadata.count("test_check_in.py"), 1)
        self.assertNotIn("test_check_in.py", checkin)
        self.assertIn("check_pull_request.py --event", checkin)
        for job in ("precheck", "commit-message-check"):
            section = checkin.split(f"\n  {job}:\n")[1].split("    uses:", 1)[0]
            self.assertIn("github.event.action != 'converted_to_draft'", section)

    def test_rebased_dco_range_excludes_new_target_commits(self):
        workflow = (Path(__file__).resolve().parents[1] / "commit-message-check.yml").read_text()
        self.assertIn("fetch-depth: 0", workflow)
        self.assertIn("BASE_REF: ${{ github.event.pull_request.base.ref }}", workflow)
        self.assertNotIn("github.event.pull_request.base.sha", workflow)
        self.assertIn('git rev-parse --verify "refs/remotes/origin/$BASE_REF^{commit}"', workflow)
        self.assertIn('git rev-list --reverse "$base..$HEAD_SHA"', workflow)

    def test_every_pr_hardware_job_reloads_policy_and_checks_before_allocation(self):
        workflow = (Path(__file__).resolve().parents[1] / "pr-test-ppu.yml").read_text()
        self.assertNotIn("verified_attempt", workflow)
        self.assertNotIn("outputs.waiting", workflow)
        self.assertIn("ref: refs/heads/${{ github.event.repository.default_branch }}", workflow)
        self.assertIn("path: .approval-policy", workflow)
        self.assertIn('if [ "$NUMBER" = "86" ] && [ ! -f "$policy" ]', workflow)
        for job in ("build-test",):
            section = workflow.split(f"\n  {job}:\n", 1)[1].split("\n  tests-gate:", 1)[0]
            needs, steps = section.split("\n    steps:\n", 1)
            self.assertIn("pull-request-check", needs)
            before_hardware = steps.split("uses: t-head/ci-infra/cluster-run", 1)[0]
            if "- *hardware-policy" in before_hardware:
                self.assertIn("- *hardware-policy\n      - *hardware-approval", before_hardware)
                continue
            policy = before_hardware.split("name: Load current approval policy", 1)[1]
            self.assertEqual(policy.count("if: github.event_name == 'pull_request'\n"), 2)
            self.assertIn('python3 -I "$policy" verify', policy)
            self.assertNotIn("github.run_attempt", policy.split('python3 -I "$policy" verify')[0])

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_hardware_recheck_catches_revoked_approval(self, api, pages):
        api.return_value = self.pr
        files = [{"filename": "src/main.cc"}]
        pages.side_effect = [files, [], [self.bot, self.vote(self.extra)], [self.pr],
                             files, [], [self.bot, self.vote(self.extra, "DISMISSED")]]
        routing.verify_approval(7)
        with self.assertRaisesRegex(RuntimeError, "main approval"):
            routing.verify_approval(7)

    def test_manual_main_handoff_on_test_only_pr(self):
        for login, uid in routing.OWNERS["main"]:
            reviewer = {"id": uid, "login": login, "type": "User"}
            self.pr["requested_reviewers"] = [reviewer]
            for manual in (True, False):
                events = [self.request_event(reviewer, 1, manual=manual)]
                expected = [] if manual else [routing.OWNERS["ci"][0][0]]
                self.assertEqual(routing.decisions(self.pr, "ci", [], events=events)[0], expected)

    def test_manual_handoff_to_additional_approver_is_preserved(self):
        self.pr["requested_reviewers"] = [{"id": self.extra}]
        invite, missing = routing.decisions(self.pr, "main", [])
        self.assertEqual(invite, [])
        self.assertIn("main approval", missing)

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_retry_rejects_removed_approver_with_unchanged_review(self, api, pages):
        api.return_value = self.pr
        pages.side_effect = {"pulls/7/files": [{"filename": "src/main.cc"}], "issues/7/events": [],
                             "pulls/7/reviews": [self.bot, self.vote(self.extra)], "pulls": [self.pr]}.__getitem__
        routing.verify_approval(7)
        with mock.patch.object(routing, "FULL_APPROVERS", routing.FULL_APPROVERS - {self.extra}):
            with self.assertRaisesRegex(RuntimeError, "main approval"):
                routing.verify_approval(7)

    def test_saved_draft_cannot_replace_ready_hardware_gate(self):
        checkin = (Path(__file__).resolve().parents[1] / "pr-test-ppu.yml").read_text()
        group = " ".join(checkin.split("\nconcurrency:\n", 1)[1].split("cancel-in-progress:", 1)[0].split())
        gate = checkin.split("\n  tests-gate:\n", 1)[1].split("\n    needs:", 1)[0]
        self.assertNotIn("metadata-edit", group)
        self.assertIn("github.event.pull_request.draft && (github.event.action != 'converted_to_draft' || "
                      "github.run_attempt != '1') && format('draft-{0}', github.event.pull_request.number)", group)
        self.assertTrue(group.endswith("|| github.event.pull_request.number || github.ref }}"))
        self.assertIn("github.event.pull_request.draft && 'No hardware for drafts' ||", gate)
        self.assertIn("|| 'sailbandwidth Tests Gate' }}", gate)

    @staticmethod
    def target_change(identifier):
        return {"event": "base_ref_changed", "id": identifier, "created_at": "2026-01-01T00:00:01Z"}

    @staticmethod
    def target_note(identifier, sha, author=routing.ACTIONS_BOT):
        return {"user": {"id": author}, "body": f"<!-- module-review-base:{identifier} {sha} -->"}

    @mock.patch.object(routing, "api")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "publish")
    def test_target_change_records_the_event_sha_once(self, publish, pages, api):
        sha = "a" * 40
        events = [self.target_change(10)]
        pages.side_effect = [events, []]
        routing.record_retarget(7, sha)
        publish.assert_called_once_with(sha, "pending", routing.NEW_HEAD)
        body = api.call_args.args[-1]
        self.assertIn(f"module-review-base:10 {sha}", body)
        self.assertIn("push a different head SHA", body)
        pages.side_effect = [events, [self.target_note(10, sha)]]
        routing.record_retarget(7, sha)
        api.assert_called_once()

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_unchanged_head_stays_pending_after_reopen_edit_approval_or_rerun(self, api, pages, publish):
        sha = "a" * 40
        self.pr.update(head={"sha": sha}, title="Updated title", body="Updated description")
        api.return_value = self.pr
        approval = dict(self.vote(self.extra, sha=sha), submitted_at="2026-01-01T00:00:05Z")
        pages.side_effect = {"pulls/7/files": [{"filename": "src/main.cc"}],
                             "issues/7/events": [self.target_change(10), {"event": "reopened"}],
                             "issues/7/comments": [self.target_note(10, sha)],
                             "pulls/7/reviews": [approval], "pulls": [self.pr]}.__getitem__
        for manage in (True, False):
            routing.refresh(7, expected_sha=sha, manage_requests=manage)
            publish.assert_called_with(sha, "pending", routing.NEW_HEAD)
        with mock.patch.dict("os.environ", {"HEAD_SHA": sha, "BASE_REF": "main"}):
            with self.assertRaisesRegex(RuntimeError, "push a different head SHA"):
                routing.verify_approval(7)
        self.assertNotIn(mock.call("pulls/7/reviews"), pages.call_args_list)

    @mock.patch.object(routing, "pages")
    def test_new_head_requires_its_own_approval_and_next_retarget_locks_it_again(self, pages):
        old, new = "a" * 40, "b" * 40
        self.pr["head"]["sha"] = new
        first, second = self.target_change(10), self.target_change(11)
        notes = [self.target_note(10, old)]
        approval = dict(self.vote(self.extra, sha=new), submitted_at="2026-01-01T00:00:05Z")
        for vote in (dict(approval, commit_id=old), dict(approval, submitted_at=first["created_at"])):
            pages.side_effect = [notes, [vote]]
            self.assertIn("main approval", routing.evaluate(self.pr, "main", [first])[1])
        pages.side_effect = [notes, [approval], [self.pr]]
        self.assertEqual(routing.evaluate(self.pr, "main", [first])[1], [])
        pages.side_effect = [notes + [self.target_note(11, new)]]
        self.assertEqual(routing.evaluate(self.pr, "main", [second, first])[1], [routing.NEW_HEAD])

    @mock.patch.object(routing, "pages")
    def test_missing_or_untrusted_record_cannot_unlock_target(self, pages):
        first, second = self.target_change(10), self.target_change(11)
        pages.return_value = [self.target_note(10, "a" * 40), self.target_note(11, "b" * 40, author=99)]
        self.assertEqual(routing.evaluate(self.pr, "main", [first, second])[1], [routing.MISSING_RECORD])

    def test_target_change_invalidates_snapshot(self):
        with self.assertRaises(RuntimeError):
            routing.check_snapshot(self.pr, dict(self.pr, base={"sha": "base", "ref": "release/v2.3.0"}))

    def test_backup_comment_does_not_replace_owner_invitation(self):
        for area, (primary, backup) in routing.OWNERS.items():
            votes = [self.vote(backup[1], "COMMENTED")]
            self.assertEqual(routing.decisions(self.pr, area, votes)[0], [primary[0]])
            self.pr["requested_reviewers"] = [{"id": backup[1]}]
            self.assertEqual(routing.decisions(self.pr, area, votes)[0], [])
            self.pr["requested_reviewers"] = []

    @staticmethod
    def request_event(reviewer, index, manual=False, removed=False):
        actor = {"type": "User", "id": 99} if manual else {"type": "Bot", "id": routing.ACTIONS_BOT}
        return {"id": index, "created_at": "2026-01-01T00:00:00Z", "actor": actor,
                "event": "review_request_removed" if removed else "review_requested",
                "requested_reviewer": reviewer}

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_mixed_update_only_replaces_automatic_test_request(self, api, pages, publish):
        auto, manual = [{"id": uid, "login": login, "type": "User"} for login, uid in routing.OWNERS["ci"]]
        self.pr.update(requested_reviewers=[auto, manual], changed_files=2)
        events = [self.request_event(auto, 1), self.request_event(manual, 2, manual=True)]
        files = [{"filename": "tests/test_case.py"}, {"filename": ".github/workflows/pr-test-ppu.yml"}]
        pages.side_effect = [files, events, [], events, []]
        owner = routing.OWNERS["main"][0][0]
        api.side_effect = [self.pr, self.pr, self.pr, {}, {"requested_reviewers": [{"login": owner}]}]
        routing.refresh(7)
        self.assertEqual(api.call_args_list[-2:], [
            mock.call("pulls/7/requested_reviewers", "--method", "DELETE", "-f", "reviewers[]=" + auto["login"]),
            mock.call("pulls/7/requested_reviewers", "-f", "reviewers[]=" + owner)])
        self.assertEqual(publish.call_args.args[1], "pending")

    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_manual_rerequest_before_withdrawal(self, api, pages):
        user = {"id": routing.OWNERS["ci"][0][1], "type": "User"}
        self.pr["requested_reviewers"] = [user]
        auto = self.request_event(user, 1)
        api.return_value = self.pr
        pages.return_value = [self.request_event(user, 3, manual=True), auto,
                              self.request_event(user, 2, removed=True)]
        routing.withdraw_obsolete(self.pr, "main", [auto])
        api.assert_called_once_with("pulls/7")

    @mock.patch.object(routing, "refresh")
    @mock.patch.object(routing, "pages")
    def test_close_or_push_only_refreshes_the_sole_remaining_pr(self, pages, refresh):
        closed = dict(self.pr, number=8, state="closed")
        moved = dict(self.pr, number=8, head={"sha": "different"})
        for former in (closed, moved):
            pages.return_value = [self.pr, former]
            routing.refresh_remaining("new")
            refresh.assert_called_once_with(7, expected_sha="new", manage_requests=False)
            refresh.reset_mock()
        for current in ([], [self.pr, dict(self.pr, number=8)]):
            pages.return_value = current
            routing.refresh_remaining("new")
            refresh.assert_not_called()

    @mock.patch.object(routing.subprocess, "check_output")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_human_severity_is_advisory_but_requested_changes_still_block(self, api, pages, publish, query):
        for state, verdict in (("COMMENTED", "success"), ("CHANGES_REQUESTED", "pending")):
            review = dict(self.vote(self.extra, state), body="Required: [High] example")
            api.side_effect = [self.pr, dict(self.pr, base={"ref": "main", "sha": "advanced"})]
            # A blocking change request short-circuits the shared-head lookup.
            pages.side_effect = {
                "pulls/7/files": [{"filename": "src/main.cc"}],
                "issues/7/events": [],
                "pulls/7/reviews": [self.bot, self.vote(self.extra), review],
                "pulls": [self.pr],
                "pulls/7/comments": [],
            }.__getitem__
            routing.refresh(7, manage_requests=False)
            self.assertEqual(publish.call_args.args[1], verdict)
            pages.assert_called_with("pulls/7/comments")
        query.assert_not_called()

    @mock.patch.object(routing, "pages")
    def test_shared_head_cannot_publish_success_in_either_order(self, pages):
        second = dict(self.pr, number=8)
        for items in ([self.pr, second], [second, self.pr]):
            for pr in items:
                pages.side_effect = [[], [self.bot, self.vote(self.extra)], items]
                self.assertEqual(routing.evaluate(pr, "main")[1], [routing.SHARED])

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing, "api")
    def test_verify_rejects_obsolete_runs(self, api):
        for changes in (dict(state="closed"), dict(draft=True), dict(head={"sha": "other"}),
                        dict(base={"ref": "release/v2.3.0"})):
            api.return_value = dict(self.pr, **changes)
            with self.assertRaises(RuntimeError):
                routing.verify_approval(7)

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing.subprocess, "check_output")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_one_live_approval_check_before_hardware(self, api, pages, query, sleep):
        api.return_value = self.pr
        files = [{"filename": "src/main.cc"}]
        pages.side_effect = [files, [], [self.bot, self.vote(88)]]
        with self.assertRaisesRegex(RuntimeError, "main approval"):
            routing.verify_approval(7)
        pages.side_effect = [files, [], [self.bot, self.vote(self.extra)], [self.pr]]
        routing.verify_approval(7)
        query.assert_not_called()
        sleep.assert_not_called()

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_abandon_refresh_on_head_change(self, api, pages, publish):
        api.side_effect = [self.pr, dict(self.pr, head={"sha": "newer"})]
        pages.side_effect = [[{"filename": "src/main.cc"}], [], []]
        with self.assertRaises(RuntimeError):
            routing.refresh(7)
        publish.assert_called_once_with("new", "pending", "Checking module approvals")

    def notification_event(self):
        return {"repository": {"id": 1}, "workflow_run": {
            "event": "pull_request", "path": ".github/workflows/pr-test-ppu.yml",
            "repository": {"id": 1}, "head_repository": {"id": 2}, "head_branch": "test",
            "head_sha": "a" * 40, "display_title": "999", "pull_requests": []}}

    @mock.patch.object(routing, "assign")
    @mock.patch.object(routing, "refresh")
    @mock.patch.object(routing, "pages")
    def test_fork_review_never_routes_by_title(self, pages, refresh, assign):
        event = self.notification_event()
        association = {"number": 7, "base": {"repo": {"id": 1}},
                       "head": {"repo": {"id": 2}, "ref": "test", "sha": "a" * 40}}
        unrelated = dict(association, number=999, head=dict(association["head"], repo={"id": 3}))
        pages.return_value = [unrelated, association]
        routing.notification(event)
        pages.assert_called_once_with("pulls")
        refresh.assert_called_once_with(7, expected_sha="a" * 40, manage_requests=False)
        assign.assert_not_called()
        refresh.reset_mock()
        event["workflow_run"]["pull_requests"] = [unrelated]
        routing.notification(event)
        refresh.assert_not_called()
        event["workflow_run"]["pull_requests"] = [association]
        routing.notification(event)
        refresh.assert_called_once_with(7, expected_sha="a" * 40, manage_requests=False)
        refresh.reset_mock()
        run = event["workflow_run"]
        for invalid in (dict(run, event="push"), dict(run, path=".github/workflows/pull-request-check.yml")):
            with self.assertRaises(ValueError):
                routing.notification(dict(event, workflow_run=invalid))
        refresh.assert_not_called()
        event["workflow_run"]["repository"] = {"id": 4}
        with self.assertRaises(ValueError):
            routing.notification(event)

    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "api")
    def test_lookup_failure_blocks_verified_head_and_retries(self, api, publish, sleep):
        api.side_effect = subprocess.CalledProcessError(1, "gh")
        with self.assertRaises(subprocess.CalledProcessError):
            routing.refresh(7, expected_sha="new")
        self.assertEqual(api.call_count, 3)
        self.assertEqual(publish.call_args.args[:2], ("new", "error"))
        publish.reset_mock()
        api.side_effect = [self.pr]
        routing.refresh(7, expected_sha="outdated")
        publish.assert_not_called()

    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "refresh")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    def test_fork_lookup_retries_after_invalidation_failure(self, pages, publish, refresh, sleep):
        event = self.notification_event()
        sha = event["workflow_run"]["head_sha"]
        association = {"number": 7, "base": {"repo": {"id": 1}},
                       "head": {"repo": {"id": 2}, "ref": "test", "sha": sha}}
        pages.side_effect = [subprocess.TimeoutExpired("gh", 30), OSError("offline"), [association]]
        publish.side_effect = [subprocess.CalledProcessError(1, "gh"), None]
        routing.notification(event)
        self.assertEqual(pages.call_args_list, [mock.call("pulls")] * 3)
        self.assertEqual(sleep.call_args_list, [mock.call(1), mock.call(2)])
        self.assertEqual([call.args[:2] for call in publish.call_args_list], [(sha, "error")] * 2)
        refresh.assert_called_once_with(7, expected_sha=sha, manage_requests=False)

    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "refresh")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages", side_effect=OSError("offline"))
    def test_failed_fork_lookup_invalidates_once_and_never_trusts_title(self, pages, publish, refresh, sleep):
        event = self.notification_event()
        with self.assertRaisesRegex(OSError, "offline"):
            routing.notification(event)
        self.assertEqual(pages.call_count, 3)
        self.assertEqual(publish.call_count, 1)
        self.assertEqual(publish.call_args.args[:2], (event["workflow_run"]["head_sha"], "error"))
        refresh.assert_not_called()
        publish.reset_mock()
        event["workflow_run"]["path"] = ".github/workflows/other.yml"
        with self.assertRaises(ValueError):
            routing.notification(event)
        publish.assert_not_called()

    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "publish", side_effect=OSError("write failed"))
    @mock.patch.object(routing, "api")
    def test_write_outage_does_not_abort_or_mask_lookup(self, api, publish, sleep):
        api.side_effect = [ValueError("bad response"), self.pr]
        self.assertEqual(routing.initial_lookup("pulls/7", "new"), self.pr)
        self.assertEqual(api.call_count, 2)
        publish.reset_mock()
        api.side_effect = ValueError("read failed")
        with self.assertRaisesRegex(ValueError, "read failed"):
            routing.initial_lookup("pulls/7", "new")
        self.assertEqual(publish.call_count, 3)

    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_notification_retry_cannot_issue_invitations(self, api, pages, publish, sleep):
        api.side_effect = [subprocess.TimeoutExpired("gh", 30), self.pr, self.pr]
        pages.side_effect = [[{"filename": "src/main.cc"}], [], [], []]
        routing.refresh(7, expected_sha="new", manage_requests=False)
        self.assertEqual(api.call_args_list, [mock.call("pulls/7")] * 3)
        self.assertEqual([c.args[1] for c in publish.call_args_list], ["error", "pending", "pending"])

    @mock.patch.object(routing, "api")
    def test_default_branch_commit_with_one_open_backport(self, api):
        backport = dict(self.pr, base={"ref": "release/v2.3.0", "sha": "release"})
        merged = dict(self.pr, number=5, state="closed")
        unrelated = dict(self.pr, number=8, head={"sha": "another"})
        api.return_value = [merged, unrelated, backport]
        self.assertEqual(routing.open_heads(backport["head"]["sha"]), {7})
        api.assert_called_once_with("pulls?per_page=100&page=1")
        api.return_value = [backport, dict(self.pr, number=9)]
        self.assertEqual(routing.open_heads(backport["head"]["sha"]), {7, 9})
        api.return_value = [unrelated]
        self.assertEqual(routing.open_heads(backport["head"]["sha"]), set())

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_draft_has_no_reviewer_writes_until_ready(self, api, pages, publish):
        self.pr["draft"] = True
        api.side_effect = [self.pr, self.pr]
        pages.side_effect = [[{"filename": "src/main.cc"}], [], []]
        routing.refresh(7)
        self.assertEqual(api.call_args_list, [mock.call("pulls/7"), mock.call("pulls/7")])
        self.assertEqual(publish.call_args.args[1], "pending")
        self.pr["draft"] = False
        owner = routing.OWNERS["main"][0][0]
        api.side_effect = [self.pr, self.pr, {"requested_reviewers": [{"login": owner}]}]
        pages.side_effect = [[{"filename": "src/main.cc"}], [], [], []]
        routing.refresh(7)
        api.assert_called_with("pulls/7/requested_reviewers", "-f", f"reviewers[]={owner}")


class ThreadLookupTests(unittest.TestCase):
    @mock.patch.dict("os.environ", {"GITHUB_REPOSITORY": "example/project"})
    @mock.patch.object(routing.subprocess, "check_output")
    def test_resolved_thread_root_ids_across_pages(self, query):
        def page(cid, resolved):
            node = {"isResolved": resolved, "comments": {"nodes": [{"fullDatabaseId": str(cid)}]}}
            return {"data": {"repository": {"pullRequest": {"reviewThreads": {"nodes": [node]}}}}}

        query.return_value = json.dumps([page(1, False), page(5000000000, True)])
        self.assertEqual(routing.resolved_threads(7), {5000000000})
        self.assertIn("--paginate", query.call_args.args[0])


class PolicyTests(unittest.TestCase):
    def test_dco_matches_raw_author_and_rejects_tool_identities(self):
        author = ("Person", "123+person@users.noreply.github.com")
        message = "chore: check identity\n\nRefs #11\nSigned-off-by: Person <123+person@users.noreply.github.com>"
        self.assertEqual(commit.check_message(message, author=author), [])
        for name in ("Claude", "Gemini", "Devin", "Alice Cursor", "Robin Codex"):
            self.assertEqual(commit.check_message(message.replace("Person", name), author=(name, author[1])), [])
        for key in ("Signed-off-by", "Co-authored-by"):
            trailer = f"\n{key}: Aider <aider@aider.chat>"
            self.assertIn(11, dict(commit.check_message(message + trailer, author=author)))
        for tool in ("ChatGPT", "Devin AI", "Claude AI", "coderabbitai[bot]", "Claude[bot]", "Gemini[bot]"):
            extra = f"\nSigned-off-by: {tool} <tool@example.org>"
            self.assertIn(11, dict(commit.check_message(message + extra, author=author)))
        for alias in ("Claude", "Gemini", "coderabbitai"):
            bot = f"\nSigned-off-by: Example <123+{alias}[bot]@users.noreply.github.com>"
            self.assertIn(11, dict(commit.check_message(message + bot, author=author)))
        for other in (("Someone", author[1]), (author[0], "other@example.org")):
            self.assertIn(11, dict(commit.check_message(message, author=other)))
        for trailer in ("Signed-off-by: Copilot <bot@example.org>", "Co-authored-by: Codex <bot@example.org>",
                        "Co-authored-by: Copilot",
                        "Signed-off-by: Name <noreply@anthropic.com>"):
            self.assertIn(11, dict(commit.check_message(message + "\n" + trailer, author=author)))

    def test_bot_aliases_and_noreply_addresses_do_not_block_human_names(self):
        address = "123+devin@users.noreply.github.com"
        prefix = "chore: check identity\n\nRefs #11\n"
        human = prefix + f"Signed-off-by: Devin <{address}>\n"
        self.assertEqual(commit.check_message(human, author=("Devin", address)), [])
        for name in ("Devin[bot]", "copilot-pull-request-reviewer[bot]", "copilot-swe-agent[bot]"):
            for alias, email in ((name, "bot@example.org"), ("Person", f"123+{name}@users.noreply.github.com")):
                message = prefix + f"Signed-off-by: {alias} <{email}>\n"
                self.assertIn(11, dict(commit.check_message(message, author=(alias, email))))
        for email in ("Copilot@users.noreply.github.com", "123+Copilot@users.noreply.github.com"):
            for key in ("Signed-off-by", "Co-authored-by"):
                self.assertIn(11, dict(commit.check_message(human + f"{key}: Person <{email}>\n")))

    def test_tool_logins_with_or_without_numeric_prefix(self):
        for login in ("codex", "coderabbitai", "devin-ai", "alice-cursor", "devin", "claude"):
            for prefix in ("", "123+"):
                address = f"{prefix}{login}@users.noreply.github.com"
                message = f"chore: check identity\n\nRefs #11\nSigned-off-by: Person <{address}>"
                rules = dict(commit.check_message(message, author=("Person", address)))
                self.assertEqual(11 in rules, login in {"codex", "coderabbitai", "devin-ai"})

    def test_issue_intent_and_additional_references(self):
        for refs, valid in (("Refs #11\nCloses #12", True), ("Refs #12", False),
                            ("Closes #11", False), ("Refs #11\nCloses #11", False)):
            findings = []
            pr.check_description(description(**{"Related issue": refs}), findings, "chore", "Refs #11")
            self.assertEqual([rule for rule, _ in findings], [] if valid else [22])

    def test_missing_primary_footer_reports_rule_22(self):
        data = {"title": "chore: add checks", "body": description(), "head_ref": "feat/add-checks",
                "base_ref": "main", "head_sha": "head"}
        with mock.patch.object(pr, "resolve_base", return_value="base"), \
                mock.patch.object(commit, "git", side_effect=["head", "head\n", "chore: add checks\n", ""]):
            self.assertEqual([rule for rule, _ in pr.check_pull_request(data)], [22])

    def test_footer_trailing_spaces(self):
        data = {"title": "chore: add checks", "body": description(), "head_ref": "feat/add-checks",
                "base_ref": "main", "head_sha": "head"}
        message = "chore: add checks\n\nCloses #11  \nSigned-off-by: Name <name@example.org>\n"
        with mock.patch.object(pr, "resolve_base", return_value="base"), \
                mock.patch.object(commit, "git", side_effect=["head", "head\n", message, ""]):
            self.assertEqual(pr.check_pull_request(data), [])

    def test_additional_open_issue_cannot_mask_closed_primary(self):
        data = {"title": "chore: add checks", "body": description(**{"Related issue": "Refs #11\nRefs #12"}),
                "head_ref": "feat/add-checks", "base_ref": "main", "head_sha": "head",
                "repository": "example/project"}
        message = "chore: add checks\n\nRefs #11\nSigned-off-by: Name <name@example.org>\n"
        with mock.patch.object(pr, "resolve_base", return_value="base"), \
                mock.patch.object(commit, "git", side_effect=["head", "head\n", message, ""]), \
                mock.patch.object(pr, "read_issue", side_effect=lambda _, n: {
                    "number": n, "state": "closed" if n == 11 else "open"}):
            self.assertIn("Refs #11", dict(pr.check_pull_request(data))[22])


def description(**changes):
    values = dict(zip(pr.SECTIONS, (
        "Add contribution checks.", "Closes #11", "- [x] Other: chore",
        "Run regression tests.", "No product behavior change.")))
    values.update(changes)
    return "\n\n".join(f"## {heading}\n\n{value}" for heading, value in values.items()) + "\n"


def check_body(body, commit_type="chore"):
    findings = []
    numbers = pr.check_description(body, findings, commit_type)
    return numbers, findings


class MarkdownTests(unittest.TestCase):
    def test_canonical_description(self):
        self.assertEqual(check_body(description()), ([11], []))

    def test_literal_markers_in_code(self):
        samples = (
            "    <!--", "\t<!--", "Literal `<!--` here.",
            "Literal ``<!-- ` example`` here.", "Literal `<!--\nmarker` here.",
            "Literal ``<!--\n` marker`` here.", "```text\n<!--\n## Summary\n```",
            "~~~text\n<!--\n## Summary\n~~~", "    ## Summary\n    <!--",
            "<pre>literal marker</pre>",
        )
        for sample in samples:
            with self.subTest(sample=sample):
                self.assertEqual(check_body(description(Validation=sample)), ([11], []))

    def test_comment_precedence_over_fences(self):
        body = description(Validation="<!--\n```\n## Summary\n```\n-->\nRan checks.")
        self.assertEqual(check_body(body), ([11], []))

    def test_comments_do_not_supply_section_content(self):
        for sample in ("", "<!-- fill this in -->", "<!-- a -->\n<!-- b -->"):
            with self.subTest(sample=sample):
                _, findings = check_body(description(Validation=sample))
                self.assertTrue(any(rule == 11 and "empty" in reason for rule, reason in findings))

    def test_unclosed_block_comment_hides_later_sections(self):
        _, findings = check_body(description(Summary="<!-- unfinished"))
        self.assertTrue(any("no '## Related issue'" in reason for _, reason in findings))

    def test_real_duplicate_heading(self):
        _, findings = check_body(description() + "\n## Summary\n\nDuplicate.\n")
        self.assertTrue(any(rule == 11 and "exactly one" in reason for rule, reason in findings))

    def test_heading_in_nested_content_is_not_a_section(self):
        for sample in ("> ## Summary\n> Quoted example.", "- ## Summary\n  Nested example."):
            with self.subTest(sample=sample):
                self.assertEqual(check_body(description(Validation=sample)), ([11], []))

    def test_section_order(self):
        body = description().replace("## Summary", "## Validation", 1)
        body = body.replace("## Validation\n\nRun", "## Summary\n\nRun", 1)
        _, findings = check_body(body)
        self.assertTrue(any(rule == 11 and "order" in reason for rule, reason in findings))

    def test_nonrendered_checkboxes_never_count(self):
        samples = (
            "```text\n- [x] Other: chore\n```", "~~~\n- [x] Other: chore\n~~~",
            "    - [x] Other: chore", "\t- [x] Other: chore",
            "`- [x] Other: chore`", "<!--\n- [x] Other: chore\n-->",
            "> - [x] Other: chore", "- `[x] Other: chore`",
            "<pre>\n- [x] Other: chore\n</pre>",
        )
        for sample in samples:
            with self.subTest(sample=sample):
                _, findings = check_body(description(**{"Change type": sample}))
                self.assertTrue(any(rule == 12 and "selects 0" in reason for rule, reason in findings))

    def test_rendered_checkbox_and_code_example(self):
        block = "    - [x] Feature\n\n- [x] Other: chore\n- [ ] Bug fix\n\n```\n- [x] Feature\n```"
        self.assertEqual(check_body(description(**{"Change type": block})), ([11], []))

    def test_multiple_checked_types(self):
        _, findings = check_body(description(**{"Change type": "- [x] Other: chore\n- [X] Feature"}))
        self.assertTrue(any(rule == 12 and "selects 2" in reason for rule, reason in findings))

    def test_continued_selection_is_counted(self):
        for suffix in ("\n  Additional context.", "\n\n  Separate explanatory paragraph."):
            with self.subTest(suffix=suffix):
                body = description(**{"Change type": "- [x] Feature" + suffix})
                self.assertEqual(check_body(body, "feat"), ([11], []))

    def test_continued_selection_cannot_hide_multiple_selections(self):
        block = "- [x] Feature\n  Additional context.\n- [x] Other: chore"
        _, findings = check_body(description(**{"Change type": block}))
        self.assertTrue(any(rule == 12 and "selects 2" in reason for rule, reason in findings))

    def test_empty_checked_labels_are_not_ignored(self):
        for item in ("- [x]", "- [x] ", "- [x]\n  Additional context."):
            with self.subTest(item=item):
                _, findings = check_body(description(**{"Change type": item}))
                self.assertTrue(any(rule == 12 and "unsupported" in reason for rule, reason in findings))
                _, findings = check_body(description(**{"Change type": item + "\n- [x] Other: chore"}))
                self.assertTrue(any(rule == 12 and "selects 2" in reason for rule, reason in findings))

    def test_change_type_mapping(self):
        for kind, label in (("feat", "Feature"), ("fix", "Bug fix"), ("refactor", "Refactor"),
                            ("chore", "Other: chore"), ("docs", "Other: docs"),
                            ("test", "Other: test"), ("perf", "Other: perf")):
            with self.subTest(kind=kind):
                self.assertEqual(check_body(description(**{"Change type": f"- [x] {label}"}), kind), ([11], []))
                _, findings = check_body(description(**{"Change type": "- [x] Other: unknown"}), kind)
                self.assertTrue(any(rule == 12 for rule, _ in findings))

    def test_other_requires_space_and_nonempty_label(self):
        for kind in (None, "custom", "chore"):
            for label in ("Other:chore", "Other:", "Other: "):
                with self.subTest(kind=kind, label=label):
                    _, findings = check_body(description(**{"Change type": f"- [x] {label}"}), kind)
                    self.assertTrue(any(rule == 12 for rule, _ in findings))

    def test_issue_references_are_plain_top_level_lines(self):
        invalid = ("N/A", "Closes #0", "Refs another/project#11", "`Closes #11`",
                   "```\nCloses #11\n```", "    Closes #11", "> Closes #11",
                   "- Closes #11", "<!-- Closes #11 -->", "Refs #1\u0662")
        for sample in invalid:
            with self.subTest(sample=sample):
                numbers, findings = check_body(description(**{"Related issue": sample}))
                self.assertEqual(numbers, [])
                self.assertTrue(any(rule == 11 for rule, _ in findings))

    def test_issue_numbers_are_deduplicated(self):
        body = description(**{"Related issue": "<!-- hint -->\nCloses #11\nRefs #12\nRefs #11"})
        self.assertEqual(check_body(body), ([11, 12], []))

    def test_examples_elsewhere_do_not_supply_an_issue(self):
        body = description(**{"Related issue": "Refs #12", "Validation": "```text\nCloses #11\n```"})
        numbers, findings = check_body(body)
        self.assertEqual((numbers, findings), ([12], []))
        lookup = mock.Mock(return_value={"number": 12, "state": "closed"})
        pr.check_open_issues("example/project", numbers, findings, lookup)
        lookup.assert_called_once_with("example/project", 12)
        self.assertTrue(any(rule == 11 for rule, _ in findings))

    def test_sensitive_content_checks_still_apply(self):
        for sample in ("Contact someone@example.com", "See [/home/user/work]", "See C:/private/work"):
            with self.subTest(sample=sample):
                _, findings = check_body(description(Validation=sample))
                self.assertTrue(any(rule == 13 for rule, _ in findings))
        self.assertEqual(check_body(description(Validation="Compare ratio 3:1.")), ([11], []))


class IssueStateTests(unittest.TestCase):
    def test_open_issue_is_accepted(self):
        findings = []
        pr.check_open_issues("example/project", [11], findings,
                             lambda repo, number: {"number": number, "state": "open"})
        self.assertEqual(findings, [])

    def test_closed_issue_and_open_pr_are_rejected(self):
        for issue in ({"state": "closed"}, {"state": "open", "pull_request": {}}):
            with self.subTest(issue=issue):
                findings = []
                pr.check_open_issues("example/project", [11], findings, lambda repo, number: issue)
                self.assertTrue(any(rule == 11 for rule, _ in findings))

    def test_one_open_issue_satisfies_multiple_references(self):
        findings = []
        pr.check_open_issues("example/project", [11, 12], findings,
                             lambda repo, number: {"state": "open" if number == 11 else "closed"})
        self.assertEqual(findings, [])

    def test_lookup_failure_fails_closed(self):
        findings = []
        pr.check_open_issues("example/project", [11], findings,
                             mock.Mock(side_effect=RuntimeError("API unavailable")))
        self.assertEqual(findings, [(11, "API unavailable")])

    def test_invalid_repository_does_not_call_api(self):
        lookup = mock.Mock()
        findings = []
        pr.check_open_issues("../../project", [11], findings, lookup)
        lookup.assert_not_called()
        self.assertTrue(findings)

    @mock.patch.object(pr.subprocess, "run")
    def test_read_issue_uses_fixed_host_and_argument_array(self, run):
        issue = {"number": 11, "state": "open"}
        run.return_value = mock.Mock(returncode=0, stdout=json.dumps(issue))
        self.assertEqual(pr.read_issue("example/project", 11), issue)
        self.assertEqual(run.call_args.args[0], ["gh", "api", "--hostname", "github.com",
                                                "repos/example/project/issues/11"])
        self.assertEqual(run.call_args.kwargs["timeout"], 30)

    @mock.patch.object(pr.subprocess, "run")
    def test_read_issue_rejects_errors_and_invalid_responses(self, run):
        for response in ("not-json", "[]", "{}", '{"number": 12, "state": "open"}'):
            with self.subTest(response=response):
                run.return_value = mock.Mock(returncode=0, stdout=response)
                with self.assertRaises(RuntimeError):
                    pr.read_issue("example/project", 11)
        run.return_value = mock.Mock(returncode=1, stdout="", stderr="sensitive error detail")
        with self.assertRaisesRegex(RuntimeError, "cannot query issue"):
            pr.read_issue("example/project", 11)
        for error in (OSError("missing gh"), subprocess.TimeoutExpired("gh", 30)):
            run.side_effect = error
            with self.assertRaises(RuntimeError):
                pr.read_issue("example/project", 11)

    @mock.patch.object(pr.subprocess, "check_output")
    def test_rerun_uses_live_title_body_and_rejects_obsolete_target(self, get):
        saved = {"number": 9, "state": "open", "title": "chore: add checks", "body": description(),
                 "head": {"ref": "docs/add-checks", "sha": "abc"},
                 "base": {"ref": "main", "sha": "def", "repo": {"full_name": "example/project"}}}
        event = {"repository": {"full_name": "example/project"}, "pull_request": saved}
        message = "chore: add checks\n\nCloses #11\nSigned-off-by: Name <name@example.org>\n"
        for live, expected in ((saved, 0), (dict(saved, title="other"), 1), (dict(saved, body="invalid"), 1)):
            get.return_value = json.dumps(live)
            with mock.patch("builtins.open", mock.mock_open(read_data=json.dumps(event))), \
                    mock.patch("sys.argv", ["check_pull_request.py", "--event", "event.json"]), \
                    mock.patch.object(pr, "resolve_base", return_value="base"), \
                    mock.patch.object(commit, "git", side_effect=["abc", "abc\n", message, ""]), \
                    mock.patch.object(pr, "read_issue", return_value={"state": "open"}), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(pr.main(), expected)
        for target in (dict(saved, head=dict(saved["head"], sha="other")),
                       dict(saved, base=dict(saved["base"], ref="release/v2.3.0")), dict(saved, state="closed")):
            get.return_value = json.dumps(target)
            with self.assertRaises(ValueError):
                pr.live_metadata(event)

    @mock.patch.object(pr, "check_pull_request", return_value=[])
    @mock.patch.object(pr.subprocess, "check_output")
    def test_metadata_recheck_ignores_only_base_tip_changes(self, get, check):
        saved = {"number": 9, "state": "open", "title": "chore: add checks", "body": description(),
                 "head": {"ref": "docs/add-checks", "sha": "abc"},
                 "base": {"ref": "main", "sha": "def", "repo": {"full_name": "example/project"}}}
        event = {"repository": {"full_name": "example/project"}, "pull_request": saved}
        original = json.dumps(saved)
        for changes in ({}, {"base": dict(saved["base"], sha="advanced")}):
            get.side_effect = [original, json.dumps(dict(saved, **changes))]
            self.assertEqual(pr.check_event(event, None), [])
        for changes in ({"title": "edited"}, {"body": "edited"}, {"head": dict(saved["head"], sha="moved")},
                        {"base": dict(saved["base"], ref="release/v2.3.0")}):
            get.side_effect = [original, json.dumps(dict(saved, **changes))]
            self.assertIn(11, dict(pr.check_event(event, None)))
        stale = json.dumps(dict(saved, state="closed"))
        for error in (stale, "bad json", "{}", OSError("unavailable"), subprocess.TimeoutExpired("gh", 30)):
            for reads in ([error], [original, error]):
                get.side_effect = reads
                output = io.StringIO()
                with mock.patch("builtins.open", mock.mock_open(read_data=json.dumps(event))), \
                        mock.patch("sys.argv", ["check_pull_request.py", "--event", "event.json"]), \
                        contextlib.redirect_stdout(output):
                    self.assertEqual(pr.main(), 1)
                self.assertIn("Verdict: FAIL", output.getvalue())
                self.assertIn("rule 11", output.getvalue())

    @mock.patch.object(pr, "check_pull_request", return_value=[])
    def test_event_always_enables_online_validation_for_base_repository(self, check):
        event = {"repository": {"full_name": "example/project"}, "pull_request": {
            "number": 9, "title": "chore: add checks", "body": description(),
            "head": {"ref": "docs/add-checks", "sha": "abc", "repo": {"full_name": "fork/project"}},
            "base": {"ref": "main", "sha": "def"}}}
        live = dict(event["pull_request"], state="open")
        live["base"]["repo"] = event["repository"]
        with mock.patch.object(pr.subprocess, "check_output", return_value=json.dumps(live)), \
                mock.patch("builtins.open", mock.mock_open(read_data=json.dumps(event))), \
                mock.patch("sys.argv", ["check_pull_request.py", "--event", "event.json"]), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pr.main(), 0)
        self.assertEqual(check.call_args.args[0]["repository"], "example/project")

    @mock.patch.object(pr, "live_metadata", return_value={})
    @mock.patch.object(pr, "check_pull_request")
    def test_rule_11_includes_lookup_failure_reason(self, check, metadata):
        for error in (RuntimeError("git failed"), ValueError("Obsolete PR event")):
            check.side_effect = error
            [(rule, message)] = pr.check_event({}, None)
            self.assertEqual(rule, 11)
            self.assertIn(type(error).__name__, message)
            self.assertIn(str(error), message)

    def test_full_checker_calls_online_lookup(self):
        data = {"title": "chore: add checks", "body": description(), "head_ref": "docs/add-checks",
                "base_ref": "main", "head_sha": "head", "repository": "example/project"}
        with mock.patch.object(pr, "resolve_base", return_value="base"), \
                mock.patch.object(pr.commit_rules, "git", side_effect=["head", "head\n",
                                  "chore: add checks\n\nCloses #11\nSigned-off-by: Name <name@example.org>\n", ""]), \
                mock.patch.object(pr, "read_issue", return_value={"state": "closed"}) as lookup:
            findings = pr.check_pull_request(data)
        lookup.assert_called_once_with("example/project", 11)
        self.assertEqual([rule for rule, _ in findings], [22])


class CommitMessageTests(unittest.TestCase):
    signoff = "Signed-off-by: Contributor <contributor@users.noreply.github.com>"
    reference = "Refs #11"

    def message(self, subject="chore: add checks", body="", footer=None):
        return subject + "\n\n" + (body + "\n\n" if body else "") \
            + (footer or self.reference + "\n" + self.signoff) + "\n"

    def test_accepted_messages(self):
        for body in ("", "- check metadata", "Explain the behavior.\n\nDescribe the change.",
                     "Connect to 10.0.0.1.", "Compare ratio 3:1."):
            with self.subTest(body=body):
                self.assertEqual(commit.check_message(self.message(body=body)), [])
        self.assertEqual(commit.check_message(self.message(footer="Closes #11\n" + self.signoff)), [])

    def test_title_and_body_regressions(self):
        for subject, body, rule in (("fix:", "", 1), ("fix(copy-engine): reject input", "", 2),
                                    ("fix: reject input.", "", 3), ("fix: update", "", 4),
                                    ("chore: add checks", "- check metadata.", 7),
                                    ("chore: add checks", "- check metadata\nMixed prose.", 6)):
            with self.subTest(subject=subject, body=body):
                self.assertIn(rule, {n for n, _ in commit.check_message(self.message(subject, body))})

    def test_dco_and_footer_regressions(self):
        invalid = (("Closes #11\n\n" + self.signoff, 9),
                   ("Closes 11\n" + self.signoff, 10),
                   ("Refs #11\nSigned-off-by: Contributor <a@@example.com>", 11))
        for footer, rule in invalid:
            with self.subTest(footer=footer):
                self.assertIn(rule, {n for n, _ in commit.check_message(self.message(footer=footer))})
        findings = {n for n, _ in commit.check_message("chore: add checks\n")}
        self.assertIn(10, findings)
        self.assertIn(11, findings)

    def test_cross_repository_issue_reference_is_rejected(self):
        # A cross-repository reference is a candidate: in the footer it fails
        # requirement 10, and in a body paragraph it fails requirement 9 as well.
        footer_findings = {n for n, _ in commit.check_message(
            self.message(footer="Closes other/project#11\n" + self.signoff))}
        self.assertIn(10, footer_findings)
        body_findings = {n for n, _ in commit.check_message(
            self.message(body="Closes other/project#11"))}
        self.assertIn(9, body_findings)
        self.assertIn(10, body_findings)

    def test_typed_title_whitespace_is_normalized(self):
        # Extra spaces after the colon must not bypass the subject and scope checks.
        self.assertIn(4, {n for n, _ in commit.check_message(self.message(subject="fix:  wip"))})
        self.assertIn(2, {n for n, _ in commit.check_message(self.message(subject="fix(copy-engine):  reject input"))})
        # A valid double-space typed title is still parsed and accepted.
        self.assertEqual(commit.check_message(self.message(subject="fix:  reject invalid input")), [])

    def test_typed_title_missing_separator_whitespace_is_rejected(self):
        # A typed prefix without separator whitespace must not fall back to an
        # unprefixed subject; unprefixed titles still pass.
        for subject in ("fix:update", "fix(copy-engine):reject invalid input"):
            with self.subTest(subject=subject):
                self.assertIn(1, {n for n, _ in commit.check_message(self.message(subject=subject))})
        self.assertEqual(commit.check_message(self.message(subject="update the build")), [])
        self.assertEqual(commit.check_message(self.message(subject="http://example.com documents the endpoint")), [])

    def test_missing_issue_reference_is_rejected(self):
        # A sign-off-only footer does not satisfy the mandatory reference.
        self.assertIn(10, {n for n, _ in commit.check_message(self.message(footer=self.signoff))})
        # A reference separated from the sign-offs by prose stays in the body:
        # it fails the placement requirement and leaves the footer without a
        # reference. (A reference directly above the sign-offs is absorbed
        # into the footer and reported by requirement 9 alone.)
        findings = {n for n, _ in commit.check_message(
            self.message(body="Refs #11\nMore prose.", footer=self.signoff))}
        self.assertIn(9, findings)
        self.assertIn(10, findings)

    def test_non_latin_signoff_name_is_accepted(self):
        # A sign-off carries the contributor's Git identity, which may be
        # non-Latin; requirement 12 applies to the message prose, not trailers.
        signoff = "Signed-off-by: 张三 <contributor@users.noreply.github.com>"
        self.assertEqual(commit.check_message(self.message(footer=self.reference + "\n" + signoff)), [])
        self.assertIn(12, {n for n, _ in commit.check_message(self.message(body="修复构建问题"))})

    def test_wip_prefix_checked_on_full_title(self):
        # A WIP marker in the type position (before the colon) is rejected too.
        for title in ("wip: add checks", "WIP:  add checks", "wip-add checks",
                      "wip_add checks", "WIP add checks", "wip"):
            with self.subTest(title=title):
                self.assertIn(4, {n for n, _ in commit.check_message(self.message(subject=title))})
        for title in ("wipe stale cache", "fix: wipe stale cache"):
            with self.subTest(title=title):
                self.assertEqual(commit.check_message(self.message(subject=title)), [])

    def test_unicode_digit_issue_reference_is_rejected(self):
        # An Arabic-Indic digit must not be parsed as the ASCII issue number 12.
        findings = commit.check_message(self.message(footer="Refs #1\u0662\n" + self.signoff))
        self.assertTrue(any(n == 10 for n, _ in findings))
        # Unicode-digit reference attempts in the body are still detected as
        # misplaced or malformed candidates, not silently treated as prose.
        for body in ("Closes issue 1\u0662", "Refs \u0662"):
            findings = commit.check_message(self.message(body=body))
            self.assertTrue(any(n in (9, 10) for n, _ in findings), body)
        # Ordinary prose that merely starts with a keyword is still accepted.
        self.assertEqual(
            commit.check_message(self.message(body="Fix issue 12 by rejecting invalid input")), [])

    def test_version_suffixes_are_compared_completely(self):
        # Hyphenated prerelease/build identifiers and extra components are matched
        # in full so a mismatch against the project version is not missed; the exact project version
        # value and a sentence-ending period are accepted.
        version = "v2.2.1"
        for token in ("v2.2.1-rc1", "v2.2.1-rc-1", "v2.2.1-rc--1",
                      "v2.2.1+build--1", "v2.2.1.1"):
            with self.subTest(token=token):
                findings = commit.check_message(self.message(body=f"target {token}"), version)
                self.assertIn(14, {n for n, _ in findings})
        self.assertEqual(commit.check_message(self.message(body="target v2.2.1"), version), [])
        self.assertEqual(commit.check_message(self.message(body="target v2.2.1."), version), [])

    def test_version_scan_has_no_catastrophic_backtracking(self):
        # A malformed token with a long ambiguous run must be scanned in bounded
        # time; the version suffix pattern has no nested quantifier.
        import time
        evil = "target v2.2.1" + "-a" * 36 + "_"
        started = time.perf_counter()
        commit.check_message(self.message(body=evil), "v2.2.1")
        self.assertLess(time.perf_counter() - started, 2.0)


if __name__ == "__main__":
    unittest.main()
