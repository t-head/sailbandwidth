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
        self.pr = {"number": 7, "state": "open", "user": {"id": 99}, "draft": False,
                   "head": {"sha": "new"}, "base": {"sha": "base", "ref": "main"},
                   "requested_reviewers": [], "changed_files": 1}
        self.extra = next(iter(routing.EXTRA_APPROVERS.values()))
        self.bot = self.vote(routing.COPILOT, "COMMENTED")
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

    def test_only_the_configured_copilot_identity_counts(self):
        with mock.patch.object(routing, "COPILOT", 9876):
            votes = [self.bot, self.vote(self.extra)]
            self.assertIn("current Copilot review", routing.decisions(self.pr, "main", votes)[1])
            self.bot["user"]["id"] = routing.COPILOT
            self.assertEqual(routing.decisions(self.pr, "main", votes), ([], []))

    def test_recheck_latest_head_and_verdict(self):
        uid = routing.OWNERS["main"][0][1]
        for votes in ([self.vote(88)], [self.vote(uid, sha="old")],
                      [self.vote(uid), self.vote(uid, "DISMISSED")],
                      [self.vote(uid), self.vote(uid, "CHANGES_REQUESTED")]):
            self.assertTrue(routing.decisions(self.pr, "main", [self.bot, *votes])[1])
        votes = [self.bot, self.vote(uid), self.vote(uid, "COMMENTED")]
        self.assertEqual(routing.decisions(self.pr, "main", votes), ([], []))
        self.bot["commit_id"] = "old"
        self.assertIn("current Copilot review", routing.decisions(self.pr, "main", votes)[1])
        self.pr["user"]["id"] = uid
        self.assertIn("main approval", routing.decisions(self.pr, "main", votes)[1])

    def test_reinvite_after_push_and_do_not_repeat_current_request(self):
        uid = routing.OWNERS["main"][0][1]
        for head, expected in (("old", ["wensuyang"]), ("new", [])):
            vote = self.vote(uid, "COMMENTED", head)
            self.assertEqual(routing.decisions(self.pr, "main", [vote])[0], expected)

    def test_review_output_uses_all_severities_in_order(self):
        instructions = (Path(__file__).resolve().parents[2] / "copilot-instructions.md").read_text()
        self.assertIn("in the sections Blocker, High, Major, and Normal", instructions)

    def test_workflow_serializes_all_status_writers_and_checks_release_pushes(self):
        workflows = Path(__file__).resolve().parents[1]
        routing_yaml = (workflows / "review-routing.yml").read_text()
        header, jobs = routing_yaml.split("\njobs:\n")
        self.assertIn("\nconcurrency:\n  group: module-review-writers\n  queue: max\n"
                      "  cancel-in-progress: false\n", header)
        self.assertIn("review_routing.py refresh", jobs)
        self.assertIn("review_routing.py recheck", jobs)
        self.assertNotIn("concurrency:", jobs)
        self.assertNotIn("display_title", routing_yaml)
        readonly = jobs.split("\n  recheck:\n")[1]
        self.assertNotIn("issues: write", readonly)
        self.assertNotIn("pull-requests: write", readonly)
        self.assertNotIn("review_routing.py assign", readonly)
        checkin = (workflows / "pr-test-ppu.yml").read_text()
        for event in ("push", "pull_request"):
            self.assertIn(f"  {event}:\n    branches: [main, 'release/**']", checkin)

    def test_saved_draft_cannot_replace_ready_hardware_gate(self):
        checkin = (Path(__file__).resolve().parents[1] / "pr-test-ppu.yml").read_text()
        group = " ".join(checkin.split("\nconcurrency:\n", 1)[1].split("cancel-in-progress:", 1)[0].split())
        gate = checkin.split("\n  tests-gate:\n", 1)[1].split("\n    needs:", 1)[0]
        self.assertLess(group.index("metadata-edit-{0}"), group.index("draft-{0}"))
        self.assertIn("github.event.pull_request.draft && (github.event.action != 'converted_to_draft' || "
                      "github.run_attempt != '1') && format('draft-{0}', github.event.pull_request.number)", group)
        self.assertTrue(group.endswith("|| github.event.pull_request.number || github.ref }}"))
        self.assertIn("github.event.pull_request.draft && 'No hardware for drafts' ||", gate)
        self.assertIn("|| 'sailbandwidth Tests Gate' }}", gate)

    @mock.patch.object(routing, "unresolved_high", return_value=False)
    @mock.patch.object(routing, "pages")
    def test_retarget_requires_fresh_copilot_and_human_reviews(self, pages, high):
        before, change, after = ("2026-01-01T00:00:0" + str(n) + "Z" for n in (1, 2, 3))
        events = [{"event": "base_ref_changed", "created_at": stamp} for stamp in (change, before)]
        approver = self.vote(self.extra)
        for ai_time, human_time, expected in ((before, after, ["current Copilot review"]),
                                               (change, after, ["current Copilot review"]),
                                               (after, before, ["main approval"]),
                                               (after, after, [])):
            self.bot["submitted_at"] = ai_time
            approver["submitted_at"] = human_time
            pages.side_effect = [events, [self.bot, approver], [self.pr]]
            self.assertEqual(routing.evaluate(self.pr, "main")[1], expected)
            self.assertIn(mock.call("issues/7/events"), pages.call_args_list)
        high.assert_called_once_with(7)

    @mock.patch.object(routing, "api")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "publish")
    def test_retarget_cannot_publish_an_old_copilot_verdict(self, publish, pages, api):
        change = {"event": "base_ref_changed", "created_at": "2026-01-02T00:00:00Z"}
        old = dict(self.bot, submitted_at="2026-01-01T00:00:00Z")
        new = dict(self.vote(self.extra), submitted_at="2026-01-03T00:00:00Z")
        api.return_value = self.pr
        pages.side_effect = [[{"filename": "src/main.cc"}], [change], [old, new]]
        routing.refresh(7)
        publish.assert_called_with("new", "pending", "current Copilot review")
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
        pages.side_effect = [files, events, [], events]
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

    @mock.patch.object(routing, "unresolved_high", return_value=False)
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_pending_duplicate_recovers_after_other_pr_closes(self, api, pages, publish, high):
        status = {"statuses": [{"context": routing.CHECK, "state": "pending",
                                "description": "ready for review, main approval"}]}
        api.side_effect = [[status], self.pr, self.pr]
        pages.side_effect = [[self.pr], [{"filename": "src/main.cc"}], [],
                             [self.bot, self.vote(self.extra)], [self.pr]]
        routing.recheck_threads()
        publish.assert_called_once_with("new", "success", "Approved for main")

    @mock.patch.object(routing, "unresolved_high")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_failed_recheck_invalidates_success_and_continues(self, api, pages, publish, high):
        other = dict(self.pr, number=8, head={"sha": "other"})
        high.side_effect = [subprocess.CalledProcessError(1, "gh"), True]
        status = {"statuses": [{"context": routing.CHECK, "state": "success", "description": "Approved for main"}]}
        api.side_effect = [[status], self.pr, [status], other, other]
        pulls = [self.pr, other]
        second_votes = [dict(self.bot, commit_id="other"), self.vote(self.extra, sha="other")]
        pages.side_effect = [pulls, [{"filename": "src/main.cc"}], [], [self.bot, self.vote(self.extra)],
                             [{"filename": "src/main.cc"}], [], second_votes]
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, r"\[7\]"):
            routing.recheck_threads()
        self.assertEqual(pages.call_args_list.count(mock.call("pulls")), 1)
        self.assertEqual([call.args[:2] for call in publish.call_args_list], [("new", "error"), ("other", "pending")])

    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_each_queued_writer_reloads_shared_heads(self, api, pages, publish):
        # The second writer must evaluate live data once it owns the workflow queue.
        other = dict(self.pr, number=8)
        old = {"context": routing.CHECK, "state": "success", "description": "Approved for main"}
        files = [{"filename": "src/main.cc"}]
        votes = [self.bot, self.vote(self.extra)]
        for order in (("schedule", "event"), ("event", "schedule")):
            for writer in order:
                publish.reset_mock()
                api.side_effect = ([[{"statuses": [old]}]] if writer == "schedule" else []) + [self.pr, self.pr]
                shared = [self.pr, other]
                pages.side_effect = ([shared, files, [], votes] if writer == "schedule" else [files, [], votes, shared])
                if writer == "schedule":
                    routing.recheck_threads()
                else:
                    routing.refresh(7)
                publish.assert_called_with("new", "pending", routing.SHARED)

    @mock.patch.object(routing, "unresolved_high")
    @mock.patch.object(routing, "pages")
    def test_shared_head_cannot_publish_success_in_either_order(self, pages, high):
        second = dict(self.pr, number=8)
        for items in ([self.pr, second], [second, self.pr]):
            for pr in items:
                pages.side_effect = [[], [self.bot, self.vote(self.extra)], items]
                self.assertEqual(routing.evaluate(pr, "main")[1], [routing.SHARED])
        high.assert_not_called()

    @mock.patch.object(routing, "unresolved_high")
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_thread_recheck_both_directions(self, api, pages, publish, high):
        for reopened in (True, False):
            high.return_value = reopened
            old = {"context": routing.CHECK, "id": 1, "state": "success" if reopened else "pending",
                   "description": "Approved for main" if reopened else routing.HIGH_REASON}
            status = {"statuses": [old]}
            api.side_effect = [[status], self.pr, self.pr]
            pages.side_effect = [[self.pr], [{"filename": "src/main.cc"}], [],
                                 [self.bot, self.vote(self.extra)], [self.pr]]
            routing.recheck_threads()
            self.assertEqual(publish.call_args.args[1], "pending" if reopened else "success")

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing, "api")
    def test_wait_rejects_obsolete_runs(self, api):
        for changes in (dict(state="closed"), dict(draft=True), dict(head={"sha": "other"}),
                        dict(base={"ref": "release/v2.3.0"})):
            api.return_value = dict(self.pr, **changes)
            with self.assertRaises(RuntimeError):
                routing.wait_for_approval(7)

    @mock.patch.dict("os.environ", {"HEAD_SHA": "new", "BASE_REF": "main"})
    @mock.patch.object(routing, "WAIT_ATTEMPTS", 2)
    @mock.patch.object(routing.time, "sleep")
    @mock.patch.object(routing, "evaluate")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_wait_recomputes_paths_and_times_out(self, api, pages, evaluate, sleep):
        api.side_effect = [self.pr, dict(self.pr, base={"ref": "main", "sha": "moved"})]
        pages.side_effect = [[{"filename": "tests/test_case.py"}], [{"filename": "src/main.cc"}]]
        evaluate.side_effect = [([], ["waiting"]), ([], [])]
        routing.wait_for_approval(7)
        self.assertEqual([call.args[1] for call in evaluate.call_args_list], ["ci", "main"])
        sleep.assert_called_once()
        api.side_effect = [self.pr, self.pr]
        pages.side_effect = [[{"filename": "src/main.cc"}]]
        evaluate.side_effect = [([], ["waiting"])] * 2
        with self.assertRaisesRegex(RuntimeError, "timed out"):
            routing.wait_for_approval(7)

    @mock.patch.dict("os.environ", {"GITHUB_REPOSITORY": "example/project"})
    @mock.patch.object(routing.subprocess, "check_output")
    def test_high_threads_across_pages(self, request):
        def page(body, resolved):
            thread = {"isResolved": resolved, "comments": {"totalCount": 1, "nodes": [{"body": body}]}}
            pull = {"reviewThreads": {"nodes": [thread]}}
            return {"data": {"repository": {"pullRequest": pull}}}

        for body, resolved, expected in (("Required: [High] fix", False, True),
                                         ("**[Blocker]** fix", False, True),
                                         ("[High] fixed", True, False), ("Question: ask", False, False)):
            request.return_value = json.dumps([page("text", False), page(body, resolved)])
            self.assertEqual(routing.unresolved_high(7), expected)

    @mock.patch.dict("os.environ", {"GITHUB_REPOSITORY": "example/project"})
    @mock.patch.object(routing.subprocess, "check_output")
    def test_high_in_reply_and_paginated_escalation(self, request):
        root = {"body": "Question: please check"}
        reply = {"body": "Required: [High] escalated"}
        comments = {"totalCount": 2, "nodes": [root, reply]}
        thread = {"id": "thread", "isResolved": False, "comments": comments}
        payload = {"data": {"repository": {"pullRequest": {"reviewThreads": {"nodes": [thread]}}}}}
        request.return_value = json.dumps([payload])
        self.assertTrue(routing.unresolved_high(7))
        comments["nodes"] = [root]
        pages = [{"data": {"node": {"comments": {"nodes": [row]}}}} for row in (root, reply)]
        request.side_effect = [json.dumps([payload]), json.dumps(pages)]
        self.assertTrue(routing.unresolved_high(7))
        self.assertIn("thread=thread", request.call_args.args[0])
        request.side_effect = [json.dumps([payload]), json.dumps(pages[:1])]
        with self.assertRaises(ValueError):
            routing.unresolved_high(7)
        thread["isResolved"] = True
        request.side_effect = [json.dumps([payload])]
        self.assertFalse(routing.unresolved_high(7))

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
            "event": "pull_request_review", "path": ".github/workflows/review-event.yml",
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
        pages.side_effect = [[{"filename": "src/main.cc"}], [], []]
        routing.refresh(7, expected_sha="new", manage_requests=False)
        self.assertEqual(api.call_args_list, [mock.call("pulls/7")] * 3)
        self.assertEqual([c.args[1] for c in publish.call_args_list], ["error", "pending", "pending"])

    @mock.patch.object(routing, "unresolved_high", return_value=False)
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_duplicate_opens_during_scan(self, api, pages, publish, high):
        previous = {"context": routing.CHECK, "state": "success", "description": "Approved for main"}
        api.side_effect = [[{"statuses": [previous]}], self.pr, self.pr]
        pages.side_effect = [[self.pr], [{"filename": "src/main.cc"}], [],
                             [self.bot, self.vote(self.extra)], [self.pr, dict(self.pr, number=8)]]
        routing.recheck_threads()
        pages.assert_called_with("pulls")
        publish.assert_called_once_with("new", "pending", routing.SHARED)

    @mock.patch.object(routing, "api")
    def test_default_branch_commit_with_one_open_backport(self, api):
        backport = dict(self.pr, base={"ref": "release/v2.3.0", "sha": "release"})
        merged = dict(self.pr, number=5, state="closed")
        unrelated = dict(self.pr, number=8, head={"sha": "another"})
        api.return_value = [[merged, unrelated], [backport]]
        self.assertTrue(routing.unique_head(backport))
        api.assert_called_once_with("pulls?per_page=100", "--paginate", "--slurp")
        api.return_value = [[backport], [dict(self.pr, number=9)]]
        self.assertFalse(routing.unique_head(backport))
        api.return_value = [[unrelated]]
        self.assertFalse(routing.unique_head(backport))

    @mock.patch.object(routing, "unresolved_high", return_value=True)
    @mock.patch.object(routing, "publish")
    @mock.patch.object(routing, "pages")
    @mock.patch.object(routing, "api")
    def test_later_status_page_with_reopened_thread(self, api, pages, publish, high):
        first = {"statuses": [{"context": f"check-{i}"} for i in range(30)]}
        second = {"statuses": [{"context": routing.CHECK, "state": "success",
                                "description": "Approved for main"}]}
        api.side_effect = [[first, second], self.pr, self.pr]
        pages.side_effect = [[self.pr], [{"filename": "src/main.cc"}], [], [self.bot, self.vote(self.extra)]]
        routing.recheck_threads()
        self.assertEqual(api.call_args_list[0], mock.call("commits/new/status?per_page=100", "--paginate", "--slurp"))
        publish.assert_called_once_with("new", "pending", routing.HIGH_REASON)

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
        pages.side_effect = [[{"filename": "src/main.cc"}], [], []]
        routing.refresh(7)
        api.assert_called_with("pulls/7/requested_reviewers", "-f", f"reviewers[]={owner}")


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

    def test_issue_intent_and_additional_references(self):
        for refs, valid in (("Refs #11\nCloses #12", True), ("Refs #12", False),
                            ("Closes #11", False), ("Refs #11\nCloses #11", False)):
            findings = []
            pr.check_description(description(**{"Related issue": refs}), findings, "chore", "Refs #11")
            self.assertEqual(not findings, valid)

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
            self.assertIn(11, dict(pr.check_pull_request(data)))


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

    def test_full_checker_calls_online_lookup(self):
        data = {"title": "chore: add checks", "body": description(), "head_ref": "docs/add-checks",
                "base_ref": "main", "head_sha": "head", "repository": "example/project"}
        with mock.patch.object(pr, "resolve_base", return_value="base"), \
                mock.patch.object(pr.commit_rules, "git", side_effect=["head", "head\n",
                                  "chore: add checks\n\nCloses #11\nSigned-off-by: Name <name@example.org>\n", ""]), \
                mock.patch.object(pr, "read_issue", return_value={"state": "closed"}) as lookup:
            findings = pr.check_pull_request(data)
        lookup.assert_called_once_with("example/project", 11)
        self.assertTrue(any(rule == 11 for rule, _ in findings))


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
