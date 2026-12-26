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
COPILOT = 175728472
ACTIONS_BOT = 41898282
CHECK = "Module Review"
HIGH_REASON = "unresolved High or Blocker thread"
SHARED = "Use a distinct head commit for each open PR"
WAIT_ATTEMPTS = 350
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
    return json.loads(subprocess.check_output(["gh", "api", endpoint, *options], timeout=60))


def pages(path):
    return [item for page in api(path + "?per_page=100", "--paginate", "--slurp") for item in page]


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
            or latest["base"]["ref"] != pr["base"]["ref"] or latest["base"]["sha"] != pr["base"]["sha"]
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


def decisions(pr, area, reviews, retargeted_at=None):
    """Return missing invitations and conditions preventing approval."""
    head, author = pr["head"]["sha"], pr["user"]["id"]
    pending = {user["id"] for user in pr["requested_reviewers"]}
    reviewed, verdicts = set(), {}
    copilot = False
    for review in reviews:  # REST returns reviews in chronological order.
        user = review.get("user")
        if not user or user["id"] == author:
            continue
        # Both APIs return UTC timestamps to the second. Ties cannot prove freshness.
        current = (review["commit_id"] == head and
                   (not retargeted_at or (review.get("submitted_at") or "") > retargeted_at))
        state = review["state"]
        if user["type"] == "Bot":
            if current and user["id"] == COPILOT and state == "COMMENTED":  # Copilot
                copilot = True
            continue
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
    if not copilot:
        missing.append("current Copilot review")
    eligible = (FULL_APPROVERS | (TEST_OWNERS if area == "ci" else set())) - {author}
    if any(verdicts.get(uid, (None,))[0] == "CHANGES_REQUESTED" for uid in eligible):
        missing.append("changes requested")
    if not approvals & eligible:
        missing.append(f"{area} approval")
        primary, backup = OWNERS[area]
        selected = backup if primary[1] == author else primary
        if not pr["draft"] and selected[1] not in reviewed and not ({primary[1], backup[1]} & pending):
            invite.append(selected[0])
    return invite, missing


THREADS = """
query($owner: String!, $name: String!, $number: Int!, $endCursor: String) {
  repository(owner: $owner, name: $name) {
    pullRequest(number: $number) {
      reviewThreads(first: 100, after: $endCursor) {
        nodes { id isResolved comments(first: 10) { totalCount nodes { body } } }
        pageInfo { hasNextPage endCursor }
      }
    }
  }
}
"""
HIGH = re.compile(r"^(?:Required:\s*)?\[(?:High|Blocker)\]", re.I)


COMMENTS = """
query($thread: ID!, $endCursor: String) {
  node(id: $thread) {
    ... on PullRequestReviewThread {
      comments(first: 100, after: $endCursor) {
        nodes { body }
        pageInfo { hasNextPage endCursor }
      }
    }
  }
}
"""


def thread_comments(thread):
    comments = thread["comments"]
    if len(comments["nodes"]) == comments["totalCount"]:
        return comments["nodes"]
    # The outer query paginates threads. Long discussions need their own cursor.
    result = subprocess.check_output([
        "gh", "api", "graphql", "--paginate", "--slurp", "-f", f"query={COMMENTS}",
        "-f", "thread=" + thread["id"]], timeout=60)
    rows = [row for page in json.loads(result) for row in page["data"]["node"]["comments"]["nodes"]]
    if len(rows) < comments["totalCount"]:
        raise ValueError("Incomplete review discussion. Refresh the review gate.")
    return rows


def unresolved_high(number):
    owner, name = os.environ["GITHUB_REPOSITORY"].split("/")
    result = subprocess.check_output([
        "gh", "api", "graphql", "--paginate", "--slurp", "-f", f"query={THREADS}",
        "-f", f"owner={owner}", "-f", f"name={name}", "-F", f"number={number}"], timeout=60)
    for page in json.loads(result):
        threads = page["data"]["repository"]["pullRequest"]["reviewThreads"]["nodes"]
        for thread in threads:
            if thread["isResolved"]:
                continue
            for comment in thread_comments(thread):
                if HIGH.match(comment["body"].lstrip().replace("**", "")):
                    return True
    return False


def evaluate(pr, area, events=None, heads=None):
    number = pr["number"]
    if events is None:
        events = pages(f"issues/{number}/events")
    retargeted_at = max((e["created_at"] for e in events if e["event"] == "base_ref_changed"), default=None)
    invite, missing = decisions(pr, area, pages(f"pulls/{number}/reviews"), retargeted_at)
    if not missing:
        # GitHub commit statuses are keyed by SHA, not by PR number.
        if not unique_head(pr, heads):
            missing.append(SHARED)
        elif unresolved_high(number):
            missing.append(HIGH_REASON)
    return invite, missing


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
    if (run["repository"]["id"] != repo_id or run["path"] != ".github/workflows/review-event.yml"
            or run["event"] not in {"pull_request_review", "pull_request_review_comment"}):
        raise ValueError("Unexpected review notification source")
    sha = run["head_sha"]
    source_id = (run.get("head_repository") or {}).get("id")
    if not source_id or not re.fullmatch("[0-9a-f]{40}", sha) or not run["head_branch"]:
        raise ValueError("Incomplete review notification")

    # GitHub omits pull_requests on some fork runs. Never use user-supplied run names.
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


def review_status(sha):
    batches = api(f"commits/{sha}/status?per_page=100", "--paginate", "--slurp")
    return next((s for page in batches for s in page["statuses"] if s["context"] == CHECK), None)


def unique_head(pr, heads=None):
    # Commit associations can omit open backports once the SHA is on main.
    # Use the scan snapshot for early filtering, then reload open PRs before success.
    sha = pr["head"]["sha"]
    numbers = (heads.get(sha, set()) if heads is not None else
               {p["number"] for p in pages("pulls") if p["state"] == "open" and p["head"]["sha"] == sha})
    return numbers == {pr["number"]}


def refresh(number, previous=None, heads=None, *, expected_sha=None, manage_requests=True):
    path = f"pulls/{number}"
    pr = initial_lookup(path, expected_sha)
    if pr["state"] != "open" or (expected_sha and pr["head"]["sha"] != expected_sha):
        return
    sha = pr["head"]["sha"]
    if previous is None:
        publish(sha, "pending", "Checking module approvals")
    elif sha != previous["sha"]:
        return
    area = review_area(pages(f"{path}/files"), pr)
    events = pages(f"issues/{number}/events")
    invite, missing = evaluate(pr, area, events, heads)
    check_snapshot(pr, api(path))
    if previous is None and manage_requests and not pr["draft"]:
        withdraw_obsolete(pr, area, events)
        if invite:
            args = [arg for login in invite for arg in ("-f", f"reviewers[]={login}")]
            updated = api(f"{path}/requested_reviewers", *args)
            if set(invite) - {user["login"].lower() for user in updated["requested_reviewers"]}:
                raise RuntimeError("GitHub did not accept all review requests")
    if not missing and not unique_head(pr):
        missing.append(SHARED)
    reason = ", ".join(missing) or "Approved for " + area
    print(reason)
    state = "pending" if missing else "success"
    if previous is None or (state, reason) != (previous["state"], previous["description"]):
        publish(sha, state, reason)


def recheck_threads():
    """Refresh every tracked head, even after an earlier recheck failed."""
    failures = []
    heads = {}
    for pr in pages("pulls"):
        heads.setdefault(pr["head"]["sha"], set()).add(pr["number"])
    for sha, numbers in heads.items():
        number = min(numbers)
        try:
            previous = review_status(sha)
            if previous:
                refresh(number, dict(previous, sha=sha), heads)
        except (OSError, subprocess.SubprocessError, RuntimeError, ValueError, KeyError, TypeError) as error:
            # All writers hold the same workflow lock, including this error path.
            print(f"::error::Recheck failed for PR #{number} ({type(error).__name__})")
            failures.append(number)
            try:
                publish(sha, "error", "Review verification failed. Retry the review workflow.")
            except (OSError, subprocess.SubprocessError, ValueError):
                print(f"::error::Could not publish the error for PR #{number}")
    if failures:
        raise RuntimeError(f"Review verification failed for PRs {failures}")


def wait_for_approval(number):
    """The read-only PR job checks the actual revision before allocating hardware."""
    path = f"pulls/{number}"
    base = None
    for _ in range(WAIT_ATTEMPTS):
        pr = api(path)
        if (pr["state"] != "open" or pr["draft"] or pr["head"]["sha"] != os.environ["HEAD_SHA"]
                or pr["base"]["ref"] != os.environ["BASE_REF"]):
            raise RuntimeError("This run no longer matches an open, ready PR")
        if pr["base"]["sha"] != base:
            area = review_area(pages(f"{path}/files"), pr)
            base = pr["base"]["sha"]
        _, missing = evaluate(pr, area)
        if not missing:
            print("Approved for " + area)
            return
        print("Waiting for " + ", ".join(missing), flush=True)
        time.sleep(60)
    raise RuntimeError("Review timed out. Rerun after approval.")


if __name__ == "__main__":
    action = sys.argv[1]
    if action == "recheck":
        recheck_threads()
    elif action == "notify":
        with open(os.environ["GITHUB_EVENT_PATH"], encoding="utf-8") as stream:
            notification(json.load(stream))
    elif action == "assign":
        assign(int(os.environ["NUMBER"]))
    elif action == "refresh":
        refresh(int(os.environ["NUMBER"]), expected_sha=os.environ.get("EVENT_HEAD"))
    elif action == "wait":
        wait_for_approval(int(os.environ["NUMBER"]))
    else:
        raise ValueError("Unsupported routing action")
