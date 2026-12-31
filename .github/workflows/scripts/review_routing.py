#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# See LICENSE for license information
"""Route reviews and evaluate the same head-specific policy for CI and merge."""

import json
import os
import re
import subprocess
import sys
import time
import urllib.request

# Logins are for invitations. Account IDs are authoritative for approval.
OWNERS = {
    "main": (("wensuyang", 333277982), ("honglei-lu", 340104201)),
    "ci": (("guanqi808", 340459893), ("xuyinxin-xyx", 333302477)),
}
# Additional approvals never expand the automatic invitation lists.
EXTRA_APPROVERS = {
    "honganlxh": 335730053,
    "lishusen2026": 340101345,
}
FULL_APPROVERS = {uid for _, uid in OWNERS["main"]} | set(EXTRA_APPROVERS.values())
TEST_OWNERS = {uid for _, uid in OWNERS["ci"]}
ACTIONS_BOT = 41898282
CHECK = "Module Review"
SHARED = "Use a distinct head commit for each open PR"
SCRIPTS = ".github/workflows/scripts/"


def test_path(path, author):
    """Only test runners and cases qualify. Workflow YAML and benchmark sources never do."""
    if path.startswith("tests/"):
        if path.endswith(".md") or path in {
                "tests/nightly/build_cache.py", "tests/nightly/daily_handoff.py",
                "tests/nightly/install_hpn_sdk.sh", "tests/nightly/report.py", "tests/nightly/performance.py",
                "tests/nightly/smoke_ci.py", "tests/nightly/smoke_ci.sh"}:
            return author in TEST_OWNERS
        if path in {"tests/nightly/cases.py", "tests/nightly/families.json",
                    "tests/nightly/run_cases.py"}:
            return True
        # Unknown helpers under tests/ need main review until classified.
        return bool(re.fullmatch(r"tests/(?:[^/]+/)*(?:test_[^/]+|[^/]+_test)\.(?:py|sh|cc|cpp|cu)", path))
    if not path.startswith(SCRIPTS):
        return False
    name = path.removeprefix(SCRIPTS)
    if author in TEST_OWNERS and name in {"setup_test_env.sh", "display-test-summary.py"}:
        return True
    return (name in {"casecmd.list", "pr-sailbandwidth-ut.py"}
            or bool(re.fullmatch(r"run_[^/]+_test\.sh", name)))


def review_area(files, pr):
    if not files or len(files) != pr["changed_files"]:
        raise ValueError("Incomplete changed-file list")
    # A single main path wins, including the source of a rename out of main.
    for file in files:
        for path in (file["filename"], file.get("previous_filename")):
            if path and not test_path(path, pr["user"]["id"]):
                return "main"
    return "ci"


def api(path, *options):
    endpoint = f"repos/{os.environ['GITHUB_REPOSITORY']}/{path}"
    if options:
        data = subprocess.check_output(["gh", "api", endpoint, *options], timeout=60)
        return json.loads(data) if data.strip() else None
    # Hardware runners have Python but do not require the GitHub CLI for read-only retries.
    request = urllib.request.Request("https://api.github.com/" + endpoint,
                                     headers={"Authorization": "Bearer " + os.environ["GH_TOKEN"]})
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)


def pages(path):
    items = []
    while True:
        page = api(f"{path}?per_page=100&page={len(items) // 100 + 1}")
        if not isinstance(page, list):
            raise ValueError("Expected a page of results")
        items.extend(page)
        if len(page) < 100:
            return items


def assign(number):
    path = f"issues/{number}"
    item = api(path)
    if item["state"] != "open" or item["assignees"]:
        return
    author = item["user"]
    primary, backup = OWNERS["main"]
    fallback = backup if author["id"] == primary[1] else primary
    if author["id"] not in EXTRA_APPROVERS.values():
        try:
            item = api(f"{path}/assignees", "-f", "assignees[]=" + author["login"])
        except subprocess.CalledProcessError:
            item = api(path)
        if item["assignees"] or item["state"] != "open":
            return
        print("::warning::Could not assign the author. Trying a repository owner.")
    if not api(f"{path}/assignees", "-f", "assignees[]=" + fallback[0])["assignees"]:
        raise RuntimeError(f"Missing assignee on #{number}")


def automatic_requests(events):
    """Track active requests conservatively. A human re-request takes ownership."""
    active = {}
    changes = (event for event in events if event["event"] in {"review_requested", "review_request_removed"}
               and (event.get("requested_reviewer") or {}).get("type") == "User")
    for event in sorted(changes, key=lambda e: (e["created_at"], e["id"])):
        uid = event["requested_reviewer"]["id"]
        if event["event"] == "review_request_removed":
            active.pop(uid, None)
            continue
        actor = event.get("actor") or {}
        by_actions = actor.get("type") == "Bot" and actor.get("id") == ACTIONS_BOT
        active[uid] = by_actions and active.get(uid, True)
    return {uid for uid, automatic in active.items() if automatic}


def check_snapshot(pr, latest):
    if (latest["state"] != "open" or latest["head"]["sha"] != pr["head"]["sha"]
            or latest["base"]["ref"] != pr["base"]["ref"]
            or latest["draft"] != pr["draft"]):
        raise RuntimeError("PR changed during evaluation. Refresh the review gate.")


def withdraw_obsolete(pr, area, events):
    other = OWNERS["ci" if area == "main" else "main"]
    pending = {user["id"] for user in pr["requested_reviewers"]}
    obsolete = {uid for _, uid in other} & pending & automatic_requests(events)
    if not obsolete:
        return
    # A user may have removed and manually re-requested the same person.
    number = pr["number"]
    latest = api(f"pulls/{number}")
    check_snapshot(pr, latest)
    obsolete.intersection_update(user["id"] for user in latest["requested_reviewers"])
    obsolete.intersection_update(automatic_requests(pages(f"issues/{number}/events")))
    logins = [user["login"] for user in latest["requested_reviewers"] if user["id"] in obsolete]
    if logins:
        args = [arg for login in logins for arg in ("-f", f"reviewers[]={login}")]
        api(f"pulls/{number}/requested_reviewers", "--method", "DELETE", *args)


def decisions(pr, area, reviews, retargeted_at=None, events=()):
    """Return missing invitations and conditions preventing approval."""
    head, author = pr["head"]["sha"], pr["user"]["id"]
    pending = {user["id"] for user in pr["requested_reviewers"]}
    reviewed, verdicts = set(), {}
    for review in reviews:  # REST returns reviews in chronological order.
        user = review.get("user")
        if not user or user["id"] == author:
            continue
        # Both APIs return UTC timestamps to the second. Ties cannot prove freshness.
        current = (review["commit_id"] == head and
                   (not retargeted_at or (review.get("submitted_at") or "") > retargeted_at))
        state = review["state"]
        if user["type"] != "User" or state == "PENDING":
            continue
        if current and state != "DISMISSED":
            reviewed.add(user["id"])
        if state in {"APPROVED", "CHANGES_REQUESTED", "DISMISSED"}:
            verdicts[user["id"]] = (state, current)

    approvals = {uid for uid, vote in verdicts.items() if vote == ("APPROVED", True)}
    invite, missing = [], []
    if pr["draft"]:
        missing.append("ready for review")
    eligible = (FULL_APPROVERS | (TEST_OWNERS if area == "ci" else set())) - {author}
    if any(verdicts.get(uid, (None,))[0] == "CHANGES_REQUESTED" for uid in eligible):
        missing.append("changes requested")
    if not approvals & eligible:
        missing.append(f"{area} approval")
        primary, backup = OWNERS[area]
        selected = backup if primary[1] == author else primary
        requested = eligible & pending
        if area == "ci":
            # Preserve manual main-reviewer handoffs, but not requests about to be withdrawn.
            requested -= automatic_requests(events) & {uid for _, uid in OWNERS["main"]}
        if not pr["draft"] and selected[1] not in reviewed and not requested:
            invite.append(selected[0])
    return invite, missing


NEW_HEAD = "Target changed. Rebase or amend the single commit and push a different head SHA."
MISSING_RECORD = "Missing target-change record. Rerun the routing job for the target change."


def last_retarget(events):
    return max((e for e in events if e["event"] == "base_ref_changed"),
               key=lambda e: (e["created_at"], e["id"]), default=None)


def recorded_head(number, change):
    """Only a note from Actions for this exact base change can identify the old head."""
    prefix = f"<!-- module-review-base:{change['id']} "
    for comment in pages(f"issues/{number}/comments"):
        if (comment.get("user") or {}).get("id") == ACTIONS_BOT:
            match = re.match(re.escape(prefix) + r"([0-9a-f]{40}) -->", comment.get("body") or "")
            if match:
                return match[1]
    return None


def record_retarget(number, sha):
    """Use the event head even when a push arrives before this job starts."""
    publish(sha, "pending", NEW_HEAD)
    change = last_retarget(pages(f"issues/{number}/events"))
    if not change:
        raise RuntimeError("Target change not visible yet. Rerun the routing job.")
    if not recorded_head(number, change):
        body = (f"<!-- module-review-base:{change['id']} {sha} -->\n"
                f"**Module Review** · {NEW_HEAD} The previous head was {sha[:12]}. "
                "A new push starts CI. Reopening or rerunning old jobs does not count.")
        api(f"issues/{number}/comments", "-f", "body=" + body)


def evaluate(pr, area, events=None):
    number = pr["number"]
    if events is None:
        events = pages(f"issues/{number}/events")
    change = last_retarget(events)
    if change:
        old_head = recorded_head(number, change)
        if not old_head:
            return [], [MISSING_RECORD]
        if old_head == pr["head"]["sha"]:
            return [], [NEW_HEAD]
    reviews = pages(f"pulls/{number}/reviews")
    invite, missing = decisions(pr, area, reviews, change["created_at"] if change else None, events)
    if not missing and open_heads(pr["head"]["sha"]) != {number}:
        missing.append(SHARED)
    return invite, missing


def resolved_threads(number):
    """REST comments include edits and replies but omit thread resolution."""
    query = """
    query($owner: String!, $repo: String!, $number: Int!, $endCursor: String) {
      repository(owner: $owner, name: $repo) {
        pullRequest(number: $number) {
          reviewThreads(first: 100, after: $endCursor) {
            pageInfo { hasNextPage endCursor }
            nodes { isResolved comments(first: 1) { nodes { fullDatabaseId } } }
          }
        }
      }
    }"""
    owner, repo = os.environ["GITHUB_REPOSITORY"].split("/")
    data = subprocess.check_output(["gh", "api", "graphql", "--paginate", "--slurp",
                                    "-f", "query=" + query, "-f", "owner=" + owner,
                                    "-f", "repo=" + repo, "-F", f"number={number}"], timeout=60)
    return {int(root["fullDatabaseId"]) for page in json.loads(data)
            for thread in page["data"]["repository"]["pullRequest"]["reviewThreads"]["nodes"]
            if thread["isResolved"] for root in thread["comments"]["nodes"]}


def unanswered_comments(comments, author_id, number):
    """Require an author reply to the latest eligible human feedback on each open thread."""
    def turn(comment):
        created = comment["created_at"]
        updated = comment.get("updated_at") or created
        # An edit to feedback needs a new reply. Editing an old reply does not count.
        edited = (comment.get("user") or {}).get("id") != author_id and updated > created
        # An edit wins a timestamp tie. Unedited comments retain their original order.
        return (updated if edited else created, edited, comment["id"])

    pending = {}
    for comment in sorted(comments, key=turn):
        user = comment.get("user")
        if not user or user["type"] != "User" or not (comment.get("body") or "").strip():
            continue
        thread = comment.get("in_reply_to_id") or comment["id"]
        if user["id"] == author_id:
            pending.pop(thread, None)
        elif (user["id"] in FULL_APPROVERS or user["id"] in TEST_OWNERS
              or comment.get("author_association") in {"OWNER", "MEMBER", "COLLABORATOR"}):
            pending[thread] = comment["id"]
    if not pending:
        return []
    resolved = resolved_threads(number)
    return sorted(cid for root, cid in pending.items() if root not in resolved)


def publish(sha, state, reason):
    url = f"https://github.com/{os.environ['GITHUB_REPOSITORY']}/actions/runs/{os.environ['GITHUB_RUN_ID']}"
    api(f"statuses/{sha}", "-f", f"context={CHECK}", "-f", f"state={state}",
        "-f", f"description={reason[:140]}", "-f", f"target_url={url}")


LOOKUP_ERRORS = (OSError, subprocess.SubprocessError, ValueError, TypeError, AttributeError, KeyError)


def retry_lookup(lookup, expected_sha):
    """Invalidate the verified head on a failed read without losing the read retries."""
    invalidated = False
    for attempt in range(3):
        try:
            return lookup()
        except LOOKUP_ERRORS:
            if expected_sha and not invalidated:
                try:
                    publish(expected_sha, "error", "Cannot verify the PR. Retrying review lookup.")
                except LOOKUP_ERRORS:
                    print("::warning::Could not invalidate the previous review status.")
                else:
                    invalidated = True
            if attempt == 2:
                raise
            time.sleep(2 ** attempt)


def notification_prs(event):
    """Use GitHub's run association or match a fork by repository, ref and commit."""
    run = event["workflow_run"]
    repo_id = event["repository"]["id"]
    if (run["repository"]["id"] != repo_id or run["event"] != "pull_request"
            or run["path"] != ".github/workflows/pr-test-ppu.yml"):
        raise ValueError("Unexpected check-in source")
    sha = run["head_sha"]
    source_id = (run.get("head_repository") or {}).get("id")
    if not source_id or not re.fullmatch("[0-9a-f]{40}", sha) or not run["head_branch"]:
        raise ValueError("Incomplete review notification")

    # Some fork runs omit pull_requests. Never derive PR numbers from run titles.
    def matching_prs():
        candidates = run["pull_requests"] or pages("pulls")
        return [(pr["number"], sha) for pr in candidates
                if pr["base"]["repo"]["id"] == repo_id
                and (pr["head"].get("repo") or {}).get("id") == source_id
                and pr["head"]["ref"] == run["head_branch"] and pr["head"]["sha"] == sha]

    return retry_lookup(matching_prs, sha)


def notification(event):
    for number, sha in notification_prs(event):
        refresh(number, expected_sha=sha, manage_requests=False)


def initial_lookup(path, expected_sha):
    def read_pr():
        pr = api(path)
        if not isinstance(pr, dict) or not pr.get("head", {}).get("sha") or not pr.get("state"):
            raise ValueError("Incomplete PR response")
        return pr

    return retry_lookup(read_pr, expected_sha)


def open_heads(sha):
    # Commit status is shared across PR numbers. Include open release backports.
    return {p["number"] for p in pages("pulls") if p["state"] == "open" and p["head"]["sha"] == sha}


def refresh(number, *, expected_sha=None, manage_requests=True):
    path = f"pulls/{number}"
    pr = initial_lookup(path, expected_sha)
    if pr["state"] != "open" or (expected_sha and pr["head"]["sha"] != expected_sha):
        return
    sha = pr["head"]["sha"]
    publish(sha, "pending", "Checking module approvals")
    area = review_area(pages(f"{path}/files"), pr)
    events = pages(f"issues/{number}/events")
    invite, missing = evaluate(pr, area, events)
    check_snapshot(pr, api(path))
    if missing and missing[0] in (NEW_HEAD, MISSING_RECORD):
        publish(sha, "pending", missing[0])
        return
    if manage_requests and not pr["draft"]:
        withdraw_obsolete(pr, area, events)
        if invite:
            args = [arg for login in invite for arg in ("-f", f"reviewers[]={login}")]
            updated = api(f"{path}/requested_reviewers", *args)
            if set(invite) - {user["login"].lower() for user in updated["requested_reviewers"]}:
                raise RuntimeError("GitHub did not accept all review requests")
    if not pr["draft"]:
        try:
            pending = unanswered_comments(pages(f"{path}/comments"), pr["user"]["id"], number)
        except LOOKUP_ERRORS:
            publish(sha, "error", "Cannot verify review threads. Refresh Module Review.")
            raise
        if pending:
            missing.insert(0, f"Author reply needed in {len(pending)} review thread(s)")
            for comment_id in pending:
                print(f"{pr['html_url']}#discussion_r{comment_id}")
    reason = ", ".join(missing) or "Approved for " + area
    print(reason)
    publish(sha, "pending" if missing else "success", reason)


def refresh_remaining(sha):
    """Re-evaluate a PR that no longer shares a head after a close or push."""
    remaining = open_heads(sha)
    if len(remaining) == 1:
        refresh(remaining.pop(), expected_sha=sha, manage_requests=False)


def verify_approval(number):
    """The organization gate already waited. Recheck once before using hardware."""
    path = f"pulls/{number}"
    pr = api(path)
    if (pr["state"] != "open" or pr["draft"] or pr["head"]["sha"] != os.environ["HEAD_SHA"]
            or pr["base"]["ref"] != os.environ["BASE_REF"]):
        raise RuntimeError("This run no longer matches an open, ready PR")
    area = review_area(pages(f"{path}/files"), pr)
    _, missing = evaluate(pr, area)
    if missing:
        raise RuntimeError(", ".join(missing))
    check_snapshot(pr, api(path))
    print("Approved for " + area)


if __name__ == "__main__":
    action = sys.argv[1]
    if action == "remaining":
        refresh_remaining(os.environ["RELEASED_SHA"])
    elif action == "notify":
        with open(os.environ["GITHUB_EVENT_PATH"], encoding="utf-8") as stream:
            notification(json.load(stream))
    elif action == "retarget":
        record_retarget(int(os.environ["NUMBER"]), os.environ["EVENT_HEAD"])
    elif action == "assign":
        assign(int(os.environ["NUMBER"]))
    elif action in {"refresh", "status"}:
        refresh(int(os.environ["NUMBER"]), expected_sha=os.environ.get("EVENT_HEAD"),
                manage_requests=action == "refresh")
    elif action == "verify":
        verify_approval(int(os.environ["NUMBER"]))
    else:
        raise ValueError("Unsupported routing action")
