---
name: pr-workflow
description: Decide or explain the next-action workflow label of an apache/brpc pull request, or hand off a completed review. Use with any reviewer or AI service; it does not launch an AI review or authorize repository writes.
license: Apache-2.0
---

<!--
Licensed to the Apache Software Foundation (ASF) under one
or more contributor license agreements.  See the NOTICE file
distributed with this work for additional information
regarding copyright ownership.  The ASF licenses this file
to you under the Apache License, Version 2.0 (the
"License"); you may not use this file except in compliance
with the License.  You may obtain a copy of the License at

  http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing,
software distributed under the License is distributed on an
"AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
KIND, either express or implied.  See the License for the
specific language governing permissions and limitations
under the License.
-->

# PR workflow labels

Reference proposal: <https://github.com/apache/brpc/discussions/3719>.
The status meanings and handoffs apply to other Git hosting systems too. GitHub
Actions is an adapter for observable events, not the source of review decisions.

## States

- `status/ready-for-review`: new or revised work awaiting an arranged review.
- `status/review-in-progress`: a human has started or an AI service has accepted
  the review, including an accepted task waiting to run. A request alone is not
  acceptance.
- `status/awaiting-author`: review requires author changes or clarification.
- `status/awaiting-maintainer`: a maintainer decision, verification, or approval
  is needed, including evaluation of an author's answer or disputed AI finding.
- `status/ready-to-merge`: a maintainer has accepted the current head, required
  approvals and checks pass now, and no blocking feedback remains.
- `status/blocked`: an external dependency prevents progress. The PR states the
  reason and the condition that unblocks it.

At most one status label applies. Draft/WIP and closed or merged changes have
none. Labels identify the next action, not ownership; independent reviews of
any scope are welcome and need no extra participation report.

## Review and handoff

1. Read the current head, lifecycle, labels, checks, reviews, review threads and
   relevant author replies. A review summary alone may omit outstanding feedback.
2. New work starts ready for review. Once a reviewer or service takes the task,
   it can enter in progress. Starting a tool that was rejected is not acceptance.
3. Finish the review through the ordinary review mechanism. Required author
   changes go to awaiting author; otherwise hand off to awaiting maintainer.
   Distinguish blocking findings from suggestions. Another positive review does
   not resolve existing blocking feedback.
4. An author reply requests verification, not automatic acceptance. A prepared
   code revision can return to ready for review; clarification can return directly
   to awaiting maintainer. A push alone does not answer the feedback.
5. Maintainers decide whether to request changes, arrange more review, or accept
   the current head and mark ready to merge. Passing CI or a COMMENT review alone
   does not supply that decision. Never merge merely because the label is set.

AI findings are advisory: authors can respond with code or an explanation;
maintainers settle disagreements. No author needs an AI subscription. Use an
available review service or local agent, or review directly. This skill requires
no particular model, shared personal token, AW installation, or `/triage` command.

## Decide the pending action

Apply these distinctions:

- Draft/closed/merged: no status label.
- Concrete external blocker: blocked. Normal CI execution is not a blocker.
- Unanswered blocking feedback: awaiting author.
- A reply that needs evaluation, a disputed finding, or failed/cancelled review:
  awaiting maintainer. An in-progress label must not conceal an abandoned task.
- An accepted review still handling the current handoff: review in progress.
- Explicit maintainer acceptance of the current head with merge requirements
  satisfied now: ready to merge.
- Completed review awaiting a decision: awaiting maintainer.
- No review taken up for the new or revised work: ready for review.

Keep the state when the pending action has not changed. An optional parallel
review does not delay an otherwise completed handoff. If facts do not establish
whether feedback was answered or accepted, leave that judgment to a maintainer;
do not infer approval from words such as "LGTM" in an unrelated comment.

## Using GitHub

For example, read the basic facts with:

```bash
gh pr view <number> --repo apache/brpc --json \
  number,title,isDraft,state,labels,headRefOid,reviewDecision,reviews,statusCheckRollup
gh pr checks <number> --repo apache/brpc
```

Read review threads and author replies as needed, rather than treating an old
review or unresolved disagreement as a fresh clean review. Report the current
state, proposed state, and the deciding facts. Apply a label only when authorized
by the user or by the explicitly invoked review workflow. Without label access,
report the handoff for a maintainer; do not obtain a different credential.

Immediately before writing, re-read the head, lifecycle and status labels. If
another action changed them, discard the old decision. Required merge conditions
must also still hold when marking ready to merge.

```bash
gh pr edit <number> --repo apache/brpc \
  --remove-label status/<old> --add-label status/<new>
gh pr view <number> --repo apache/brpc --json labels,headRefOid,state,isDraft
```

Omit removal or addition when that state is absent. The label APIs do not offer
compare-and-swap; do not overwrite a concurrent handoff or claim atomicity.
For blocked, include the dependency and unblock condition in a short comment.

The ordinary Action records the head when a maintainer sets ready-to-merge using
the GitHub UI or their normal CLI credentials. The labeler must have repository
write, maintain or admin permission; triage permission alone cannot grant merge
readiness. A separate automation using
`GITHUB_TOKEN` does not trigger that event: after setting the label it must read
the actual label-event ID and record the verified full head as
`<!-- pr-status-label:ready-to-merge sha=<40-character SHA> label=<event ID> -->`.
Only the workflow bot's exact record for the current label application is
trusted. Reapplying a label needs a new confirmation even on the same head;
legacy records containing only a SHA are not confirmations. A new head
invalidates readiness regardless of commit creation time.

The GitHub adapter follows the
[ASF Actions policy](https://infra.apache.org/github-actions-policy.html#a-safer-replacement-for-pull_request_target):
no workflow uses `pull_request_target`. `PR label signal` handles `status/*`
label additions; `PR activity signal` handles the other PR lifecycle events
(`opened`, `reopened`, `ready_for_review`, `converted_to_draft`, `synchronize`,
`unlabeled`, `closed`). Both have empty permissions and execute only a fixed
notification command. Review and review-thread events are intentionally omitted
from fork-context signal workflows because GitHub applies its fork approval gate
to the triggering actor (such as Copilot or outside reviewers) before evaluating
job `if:` conditions; those transitions are reconciled by the default-branch
hourly recent-activity sweep instead. The default-branch `workflow_run` receiver
performs writes, including cleanup after closure. Fork PR lookup resolves
GitHub-owned head branch/SHA associations across open and closed PRs when
`workflow_run.pull_requests` is empty.

For a label snapshot, the receiver first verifies that GitHub executed the
trusted default-branch signal definition: either the triggering head carries
the exact blob, or the PR did not alter the signal workflow relative to its
merge base with a base branch carrying that exact definition. Only then can it
use the GitHub-evaluated run name for the label, original head and event time.
These must also match the run's PR association, head and original actor, and
the current label event (plus write/maintain/admin permission for
`status/ready-to-merge`). Modified or deleted signal definitions cannot confirm
a label. Other signal titles remain untrusted and are ignored. This check reads
PR data without executing it; no artifact is used to authenticate a label.

During a label swap, the recording job may run after the job that removes the
previous label. An authorized readiness application on a PR with an unmodified
signal workflow gets up to ten minutes for its exact-head record to arrive; if
the PR modifies or deletes the signal workflow, explicit manual reconciliation
runs without a record, or the grace window expires (including on the low-frequency
scheduled sweep), readiness returns to awaiting maintainer. A recorded old head
gets no grace period. Never merge solely on an unconfirmed label.

When review-in-progress is applied, the Action records the accepted head and the
GitHub label-event ID as
`<!-- pr-status-label:review-in-progress sha=<40-character SHA> label=<event ID> -->`.
A head change requeues that recorded review, while a newer label application
protects a newly accepted task. If the new head already has a completed review,
its feedback is classified before adding any new queue label. A queued signal
records the originally accepted head even if another push has already arrived.
Automation that sets this label using
`GITHUB_TOKEN` must supply its own bot-owned record for the actual accepted head
and label-event ID. An existing in-progress label without such a record needs
human judgment about which head is being reviewed; the Action does not guess.

## Automatic synchronization boundary

`.github/workflows/pr-status-label.yml` uses only `GITHUB_TOKEN` and rules:

- PR lifecycle events maintain the initial state, remove stale readiness and
  requeue a review whose recorded head has been superseded.
- Activity notifications only wake reconciliation. PR selection uses GitHub-owned
  run associations, never a relay title or a claimed review ID. Label confirmation
  additionally requires the definition and snapshot validation described above.
  Review submissions
  and dismissal history are compared with the current label handoff; the relay
  run's time and edits to old reviews cannot replay an old completion.
- A maintainer's formal changes
  request can route to author; COMMENT reviews, outside reviewers' requests and
  approvals route to maintainer for interpretation. An approval never grants
  ready-to-merge automatically. New COMMENT reviews and outside changes requests
  also revoke existing readiness for maintainer evaluation; a positive optional
  review alone does not revoke it.
- New author conversation replies, review-thread replies and nonempty self-review
  bodies while awaiting author route to maintainer for verification. Replies
  predating an explicit manual handoff do not answer it; for automatic handoffs,
  per-request responses (including replies that raced the automatic label write)
  are preserved based on the requests outstanding when each reply was posted.
  Author self-reviews never count
  as an independent review completion. Neither prose nor a push is acceptance.
  A thread reply matches reviews that contributed to that thread before the
  reply through `in_reply_to_id`; it cannot answer another reviewer's request.
  With several outstanding formal requests at the time of a general conversation
  reply, that single comment does not automatically answer all of them.
  Maintainers can evaluate general responses and hand off explicitly.
- A withdrawal can return an automated author handoff to maintainer when it
  removes the corresponding trusted blocking opinion, including when an
  approval on the requested commit (or a proven descendant commit via PR
  commit ancestry) arrives before a subsequent push and is reconciled on the
  push or hourly sweep. An approval on an ancestor or unrelated sibling commit
  (or when ancestry cannot be confirmed after a force-push) does not clear a
  changes request. Dismissing an unrelated approval does not clear feedback;
  manual author questions still need a reply.
- CI completion checks whether an existing ready-to-merge state still satisfies
  GitHub's merge requirements. BEHIND and UNKNOWN mergeability do not confirm
  readiness (GitHub reports BEHIND only when branch protection or a ruleset
  requires an up-to-date branch; non-strict out-of-date PRs report CLEAN or
  UNSTABLE). Optional failures do
  not become blocking findings. Required checks use the test merge commit when
  it has checks/statuses, otherwise the head commit. Merge conditions and review
  feedback produce one state decision; unanswered trusted feedback takes priority
  over a generic return to maintainer.
  Before revoking readiness solely because of merge requirements, the receiver
  rechecks the target branch name and live tip read with the merge verdict.
  The PR's stored base SHA may lag the branch. A changed tip defers that
  verdict until a later check. A retargeted PR also invalidates the merge
  verdict. Independent reviews on the same head, expired confirmations and
  previously accepted heads remain actionable even when the base changes.
  A changed head aborts the reconciliation. Head, labels and label-event IDs
  remain guarded.
- Full-backlog historical scans are disabled. Two bounded default-branch
  scheduled sweeps handle non-instant transitions without fork approval prompts:
  - An hourly recent-activity sweep (`7 * * * *`, 24 runs/day) selects open
    non-draft PRs carrying active non-`status/blocked` workflow labels updated
    since the start of the UTC hour two hours prior (`currentHour - 2`), capped
    at 10 PRs per run (and 0 sync jobs when none match). Candidates are grouped
    by fixed 1-hour UTC buckets: the expiring bucket (`currentHour - 2`) is
    scanned descending with at least 5 guaranteed slots, the previous completed
    hour (`currentHour - 1`) is scanned ascending in the remaining slots, and
    current-hour updates (`currentHour`, which still have two future scans)
    only use slots left over after both earlier buckets so they cannot displace
    expiring PRs. Candidates whose `updatedAt` matches only a bot status-label
    write are placed in a lowest-priority tier so label writes from an earlier
    sweep do not displace expiring unprocessed PRs.
    This reconciles review submissions, review dismissals, and inline
    review-thread replies. If a maintainer's formal changes request arrives
    during the current handoff and the author pushes without replying before
    the next scan, that unanswered request still transitions the PR to
    `status/awaiting-author` unless the active handoff is explicitly bound to
    the current head (a recorded `status/review-in-progress` or
    `status/ready-to-merge` head, or a trusted `status/review-in-progress` or
    `status/ready-to-merge` confirmation still within its grace window).
  - A low-frequency sweep every four hours (`17 */4 * * *`, 6 runs/day) checks
    open `status/ready-to-merge` PRs (to catch base-branch conflicts or expired
    confirmation grace windows) and draft/closed/merged PRs still carrying
    workflow labels, hard-capped at 10 PRs per run (and 0 sync jobs when none
    match).
  Manual dispatch requires a specific PR number, and the trusted script rejects
  untargeted dispatches and skips legacy queued non-ready scheduled jobs. An
  unlabeled scheduled sync may recover only an interrupted bot label swap
  recorded in timeline history; it cannot enroll an unrelated or manually
  unlabeled PR.
  Ready rotation advances by its minimum guaranteed capacity, independently of
  cleanup volume, so varying cleanup counts cannot repeatedly skip a group.
  Draft and closed PRs rotate through a shared cleanup quota of at most 5,
  leaving at least 5 places for ready PRs. Draft discovery queries only PRs
  carrying workflow labels; other active enrolled PRs are not selected.

Fork lifecycle events use read-only signal workflows and a default-branch
receiver; no PR code or artifacts run with a write token. Per-PR writes are
serialized with `queue: max` (up to 100 pending jobs). Services that publish
reviews using `GITHUB_TOKEN` do not generate downstream events; they should
perform their authorized handoff for prompt updates rather than waiting for
scheduled recovery. Semantic review, AI scheduling, review-service timeout
detection, approval and merging stay with reviewers and maintainers, not this
Action. There is no per-PR AI triage command or LLM scan.

Runner admission filters ignore upstream push workflows, review/review-comment
relay events, ordinary issue comments and non-author PR conversation comments
before starting the collector. Author conversation comments are admitted
regardless of payload status labels, so replies that race an automatic
awaiting-author handoff are not suppressed. The trusted script still re-reads
current API facts before deciding or writing a state.

Event-driven handoffs and the bounded default-branch sweeps share runner
capacity with build CI, capping scheduled work to 30 collector runs and at most
330 total jobs per day (typically only a few dozen sync jobs when PRs are
actively reviewed). Before expanding periodic coverage further, measure actual
job runtime and queue delay.

### Recover a missed handoff

Run **PR status label** on the default branch with the affected `pr_number`.
Check the resulting label against the actual review task and adjust it manually
if needed. Two cases can wait indefinitely without fresh activity.

- A conflicting push can prevent the `pull_request` activity signal from
  running. An enrolled PR updated within the two-hour recent-activity window is
  still picked up on the hourly sweep; if it misses that window (or the PR is
  unlabeled), use the targeted dispatch above. If the reviewer has stopped or
  only reviewed the previous revision, request a fresh review. A targeted run
  can requeue a recorded old head. If the reviewer is still working on the new
  revision, keep the task in progress.
- If removing the old label succeeds and adding its replacement fails, the
  next scheduled collection cannot discover the unlabeled PR. Rerunning all
  jobs also repeats collection. Rerun just the failed sync job with its
  original PR number or use the targeted dispatch above.

After an automatic label write, the receiver checks the resulting head and status
labels. If a concurrent manual handoff added another state, it removes only its
own proposed label and retains the manual state. Label APIs still provide no
atomic compare-and-swap guarantee.

Undoing a conflicting label restores the manual boundary that remained valid
before the conflict, including when multiple conflicting labels were undone.

Accepted-head records are retained until a replacement label is confirmed. If a
bot swap fails after removing a superseded review label, recovery uses that
record and source label-event ID to classify the current head rather than
reviving requests on the replaced head.

Both successful and ambiguous label writes require a newer label-event ID than
the one observed before the write. The receiver retries the timeline read at
most three times; stale manual or bot events cannot bind the recheck. If the new
event remains unavailable, the recovery warning identifies the PR, state and
affected window for manual inspection. Live API timing remains unverified.
