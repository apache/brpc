// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

// Deterministic PR handoffs. All decisions use GitHub API facts, never prose
// interpretation, PR code, workflow artifacts, or a personal credential.
const STATUS = [
  'status/ready-for-review', 'status/review-in-progress',
  'status/awaiting-author', 'status/awaiting-maintainer',
  'status/ready-to-merge', 'status/blocked',
];
const READY = 'status/ready-to-merge';
const TRACKER = /^<!-- pr-status-label:ready-to-merge sha=([0-9a-f]{40}) -->$/;
const WARNING = '<!-- pr-status-label -->';
const PROGRESS = 'status/review-in-progress';
const PROGRESS_RECORD = /^<!-- pr-status-label:review-in-progress sha=([0-9a-f]{40}) label=(\d+) -->$/;
const statusOf = pr => pr.labels.map(label => label.name)
  .filter(name => STATUS.includes(name)).sort();
const active = pr => pr.state === 'open' && !pr.draft;
const unchanged = (a, b) => a.head.sha === b.head.sha && a.state === b.state
  && a.draft === b.draft && statusOf(a).join() === statusOf(b).join();
const numberOf = value => /^\d+$/.test(String(value || '')) && Number(value) > 0
  && Number.isSafeInteger(Number(value)) ? Number(value) : null;

async function collect({ github, context, idleDays = 90, now = Date.now() }) {
  const event = context.payload;
  if (context.eventName === 'issue_comment') {
    return event.issue.pull_request ? [event.issue.number] : [];
  }
  if (event.pull_request) return [event.pull_request.number];
  const { owner, repo } = context.repo;
  if (context.eventName === 'workflow_run') {
    const run = event.workflow_run;
    // Relay code and titles can be changed by a fork. Only GitHub-owned run
    // associations select PRs; the receiver reconciles API history, not a title.
    if (run.name === 'PR review signal'
        && !['pull_request_review', 'pull_request_review_comment'].includes(run.event)) return [];
    const prs = run.pull_requests?.length ? run.pull_requests
      : await github.paginate(github.rest.repos.listPullRequestsAssociatedWithCommit, {
        owner, repo, commit_sha: run.head_sha, per_page: 100,
      });
    return [...new Set(prs.filter(pr => pr.base?.repo?.full_name
      ? pr.base.repo.full_name === `${owner}/${repo}`
      : pr.base?.repo?.id && pr.base.repo.id === event.repository?.id)
      .map(pr => pr.number))];
  }
  const requested = event.inputs?.pr_number;
  if (requested) {
    const number = numberOf(requested);
    if (!number) throw new Error('pr_number must be a positive integer');
    return [number];
  }
  const days = Number(idleDays);
  if (!Number.isSafeInteger(days) || days <= 0) {
    throw new Error('PR_WORKFLOW_IDLE_DAYS must be a positive integer');
  }
  const cutoff = now - days * 86400000;
  const prs = await github.paginate(github.rest.pulls.list,
    { owner, repo, state: 'open', per_page: 100 });
  // Keep enrolled PRs even when idle. Events and explicit requests above always
  // bypass this batch-only filter; an old PR can resume through new activity.
  const numbers = prs.filter(pr => (pr.labels || []).some(label => STATUS.includes(label.name))
    || !(Date.parse(pr.updated_at) < cutoff))
    .map(pr => pr.number).sort((a, b) => a - b);
  // Bound batch work, rotating through unchanged PRs rather than letting the
  // same first page monopolize every scan. Events still synchronize their PR.
  if (numbers.length <= 20) return numbers;
  const start = (Math.floor(now / 1800000) * 20) % numbers.length;
  return [...numbers.slice(start), ...numbers.slice(0, start)].slice(0, 20);
}

async function sync({ github, context, core, number, now = Date.now() }) {
  if (!numberOf(number)) throw new Error('Invalid PR number');
  const { owner, repo } = context.repo;
  const args = { owner, repo, issue_number: number };
  const event = context.payload;
  const permissions = new Map();
  const canDecide = async username => {
    if (!username) return false;
    if (permissions.has(username)) return permissions.get(username);
    try {
      const { data } = await github.rest.repos.getCollaboratorPermissionLevel({
        owner, repo, username,
      });
      const allowed = ['write', 'maintain', 'admin'].includes(data.permission);
      permissions.set(username, allowed);
      return allowed;
    } catch (error) {
      if (error.status === 404) {
        permissions.set(username, false);
        return false;
      }
      throw error;
    }
  };
  const readPr = async () => (await github.rest.pulls.get({
    owner, repo, pull_number: number,
  })).data;
  const comments = () => github.paginate(github.rest.issues.listComments,
    { ...args, per_page: 100 });
  let history;
  const timeline = () => history ||= github.paginate(github.rest.issues.listEventsForTimeline,
    { ...args, per_page: 100 });
  const latestLabel = async name => (await timeline()).filter(item =>
    item.event === 'labeled' && item.label?.name === name).sort((a, b) =>
    (b.created_at || '').localeCompare(a.created_at || '') || b.id - a.id)[0];
  const progressRecords = async () => (await comments()).filter(comment =>
    comment.user?.login === 'github-actions[bot]' && PROGRESS_RECORD.test(comment.body.trim()));
  const dropProgress = async () => {
    for (const comment of await progressRecords()) {
      await github.rest.issues.deleteComment({ owner, repo, comment_id: comment.id });
    }
  };
  const trackers = async () => (await comments()).filter(comment =>
    comment.user?.login === 'github-actions[bot]' && TRACKER.test(comment.body.trim()));
  const dropTracker = async () => {
    for (const comment of await trackers()) {
      await github.rest.issues.deleteComment({ owner, repo, comment_id: comment.id });
    }
  };
  const recordTracker = async sha => {
    if (!/^[0-9a-f]{40}$/.test(sha || '')) throw new Error('Invalid head SHA');
    const existing = await trackers();
    const body = `<!-- pr-status-label:ready-to-merge sha=${sha} -->`;
    if (existing[0]?.body.trim() === body) return;
    if (existing.length) {
      await github.rest.issues.updateComment({ owner, repo,
        comment_id: existing[0].id, body });
    } else {
      await github.rest.issues.createComment({ ...args, body });
    }
    for (const extra of existing.slice(1)) {
      await github.rest.issues.deleteComment({ owner, repo, comment_id: extra.id });
    }
  };
  const remove = async name => {
    try {
      await github.rest.issues.removeLabel({ ...args, name });
    } catch (error) {
      if (error.status !== 404) throw error;
    }
  };
  const pr = await readPr();
  if (!active(pr)) {
    for (let attempt = 0; attempt < 3; attempt++) {
      const latest = await readPr();
      if (active(latest)) return;
      const labels = statusOf(latest);
      if (!labels.length) {
        await dropTracker();
        await dropProgress();
        return;
      }
      for (const name of labels) await remove(name);
    }
    return;
  }
  // Record exact event heads even during two-step label swaps. Ignore queued
  // label applications superseded by another application on the same head.
  const latestApplication = async name => {
    if (context.eventName !== 'pull_request_target' || event.action !== 'labeled'
        || event.label?.name !== name || event.pull_request.head.sha !== pr.head.sha
        || !statusOf(pr).includes(name)) return null;
    const label = await latestLabel(name);
    return label && label.actor?.login === event.sender?.login
      && label.created_at <= event.pull_request.updated_at ? label : null;
  };
  const readyApplication = await latestApplication(READY);
  const authorizedReady = readyApplication && await canDecide(event.sender?.login);
  if (authorizedReady && unchanged(pr, await readPr())) await recordTracker(pr.head.sha);
  const accepted = await latestApplication(PROGRESS);
  if (accepted && unchanged(pr, await readPr())) {
    await dropProgress();
    await github.rest.issues.createComment({ ...args,
      body: `<!-- pr-status-label:review-in-progress sha=${pr.head.sha} label=${accepted.id} -->` });
  }
  const current = statusOf(pr);
  if (current.length > 1) {
    if (!unchanged(pr, await readPr())) return;
    if (!(await comments()).some(comment => comment.user?.login === 'github-actions[bot]'
      && comment.body.startsWith(WARNING))) {
      await github.rest.issues.createComment({ ...args, body: `${WARNING}\n`
        + 'Multiple workflow states are set. A maintainer should retain the one '
        + `pending action: ${current.join(', ')}.` });
    }
    return;
  }
  const state = current[0];
  if (context.eventName === 'pull_request_target' && event.action === 'synchronize'
      && event.pull_request.head.sha !== pr.head.sha) return;
  const setStatus = async next => {
    if (state === next || !unchanged(pr, await readPr())) return;
    for (const name of current) await remove(name);
    if (state === READY) await dropTracker();
    if (state === PROGRESS) await dropProgress();
    // Do not add a state if a human changed the PR after removal. Label APIs
    // have no compare-and-swap; preserve unrelated labels and recheck afterward.
    const latest = await readPr();
    if (!active(latest) || latest.head.sha !== pr.head.sha || statusOf(latest).length) return;
    await github.rest.issues.addLabels({ ...args, labels: [next] });
    const landed = await readPr();
    if (!active(landed)) await remove(next);
    core.info(`PR #${number}: ${state || 'none'} -> ${next}`);
  };

  const checkReadiness = async () => {
    // Only the server's merge requirements can invalidate a manually granted
    // readiness state. A passing optional review/check never grants readiness.
    let cursor = null;
    do {
      const data = await github.graphql(`query($owner:String!, $repo:String!, $number:Int!, $cursor:String) {
        repository(owner:$owner,name:$repo) { pullRequest(number:$number) {
          headRefOid reviewDecision mergeStateStatus
          baseRef { name branchProtectionRule { requiresStrictStatusChecks } }
          commits(last:1) { nodes { commit { statusCheckRollup {
            contexts(first:100,after:$cursor) {
              pageInfo { hasNextPage endCursor }
              nodes {
                ... on CheckRun { isRequired(pullRequestNumber:$number) status conclusion }
                ... on StatusContext { isRequired(pullRequestNumber:$number) state }
              }
            }
          } } } }
        } }
      }`, { owner, repo, number, cursor });
      const merge = data.repository.pullRequest;
      if (merge.headRefOid !== pr.head.sha) return;
      const checks = merge.commits?.nodes[0]?.commit.statusCheckRollup?.contexts;
      const notPassing = checks?.nodes.some(check => check.isRequired &&
        (check.status ? check.status !== 'COMPLETED'
          || !['SUCCESS', 'NEUTRAL', 'SKIPPED'].includes(check.conclusion)
          : check.state !== 'SUCCESS'));
      let behindRequired = false;
      if (merge.mergeStateStatus === 'BEHIND') {
        behindRequired = merge.baseRef?.branchProtectionRule?.requiresStrictStatusChecks === true;
        if (!behindRequired && merge.baseRef) {
          const rules = await github.paginate(github.rest.repos.getBranchRules,
            { owner, repo, branch: merge.baseRef.name, per_page: 100 });
          behindRequired = rules.some(rule => rule.type === 'required_status_checks'
            && rule.parameters?.strict_required_status_checks_policy === true);
        }
      }
      if (behindRequired || notPassing
          || ['CHANGES_REQUESTED', 'REVIEW_REQUIRED'].includes(merge.reviewDecision)
          || ['BLOCKED', 'DIRTY'].includes(merge.mergeStateStatus)) {
        await setStatus('status/awaiting-maintainer');
        return;
      }
      cursor = checks?.pageInfo.hasNextPage ? checks.pageInfo.endCursor : null;
    } while (cursor);
  };

  // A delayed unlabeled event must not delete a newer readiness record.
  if (context.eventName === 'pull_request_target' && event.action === 'unlabeled'
      && event.label?.name === READY && state !== READY) await dropTracker();
  if (state === 'status/blocked') return; // Only its owner can interpret the unblock condition.
  const handoff = await latestLabel(state);
  const boundary = handoff?.created_at || '';
  if (state === READY) {
    if (readyApplication && !authorizedReady) {
      await setStatus('status/awaiting-maintainer');
      return;
    }
    const records = await trackers();
    if (!records.some(comment => TRACKER.exec(comment.body.trim())[1] === pr.head.sha)) {
      // Allow the authorized labeled job to record its exact event head when a
      // label swap's other job wins the queue. Never invent that accepted head
      // from the current head or from commit creation timestamps.
      const pending = !records.length && handoff && await canDecide(handoff.actor?.login)
        && now - Date.parse(boundary) < 10 * 60 * 1000;
      if (pending && !(context.eventName === 'pull_request_target'
          && event.action === 'synchronize')) {
        await checkReadiness();
        return;
      }
      await setStatus(records.length ? 'status/ready-for-review' : 'status/awaiting-maintainer');
      return;
    }
    await checkReadiness();
    if (!unchanged(pr, await readPr())) return;
  }
  if (state === PROGRESS) {
    const records = await progressRecords();
    if (records.some(comment => {
      const [, sha, id] = PROGRESS_RECORD.exec(comment.body.trim());
      return Number(id) === handoff?.id && sha !== pr.head.sha;
    })) {
      await setStatus('status/ready-for-review');
      return;
    }
  }

  // Every notification is only a wake-up. Durable API timestamps, bounded by
  // the current handoff, prevent replay and let scheduled scans recover work.
  // Edits never change a review's submitted_at or a reply's created_at.
  const allReviews = await github.paginate(github.rest.pulls.listReviews,
    { owner, repo, pull_number: number, per_page: 100 });
  const reviews = allReviews.filter(review =>
    review.user?.login !== pr.user.login && review.submitted_at
    && ['COMMENTED', 'APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'].includes(review.state))
    .sort((a, b) => a.submitted_at.localeCompare(b.submitted_at) || a.id - b.id);
  const currentReviews = reviews.filter(review => review.commit_id === pr.head.sha);
  // Without a recorded handoff, do not reinterpret historical reviews over an
  // explicit state. Unlabeled PRs can still be classified from current facts.
  if (state && !handoff) return;
  const fresh = currentReviews.filter(review => review.state !== 'DISMISSED'
    && review.submitted_at > boundary);
  const opinions = new Map();
  for (const review of reviews) {
    if (['APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'].includes(review.state)) {
      opinions.set(review.user.login, review);
    }
  }
  const requests = [];
  for (const review of opinions.values()) {
    if (review.state !== 'CHANGES_REQUESTED') continue;
    if (state !== 'status/awaiting-author' && review.commit_id !== pr.head.sha) continue;
    if (state === READY && review.submitted_at <= boundary) continue;
    if (await canDecide(review.user.login)) requests.push(review);
  }
  let allAuthorReplies = [];
  if (state === 'status/awaiting-author' || requests.length) {
    const threadReplies = await github.paginate(github.rest.pulls.listReviewComments,
      { owner, repo, pull_number: number, per_page: 100 });
    // Review bodies authored by the PR author are responses, not independent
    // review completions. Empty self-annotations cannot advance the workflow.
    allAuthorReplies = [...await comments(), ...threadReplies,
      ...allReviews.filter(review => review.state === 'COMMENTED').map(review =>
        ({ ...review, created_at: review.submitted_at }))].filter(reply =>
      reply.user?.login === pr.user.login && reply.body?.trim()
      && !reply.body.trim().startsWith('/') && reply.created_at);
  }
  const authorReplies = allAuthorReplies.filter(reply => reply.created_at > boundary);
  const unanswered = requests.some(review => !allAuthorReplies.some(reply =>
    reply.created_at > review.submitted_at
    && (state !== 'status/awaiting-author' || reply.created_at > boundary)));
  const priorOpinion = username => reviews.filter(review => review.user.login === username
    && ['APPROVED', 'CHANGES_REQUESTED'].includes(review.state)
    && review.submitted_at <= boundary).at(-1);
  const automatedAuthorHandoff = state === 'status/awaiting-author'
    && handoff?.actor?.login === 'github-actions[bot]';
  let approvalWithdrawal = false;
  if (automatedAuthorHandoff) {
    for (const review of fresh) {
      if (review.state === 'APPROVED'
          && priorOpinion(review.user.login)?.state === 'CHANGES_REQUESTED'
          && await canDecide(review.user.login)) approvalWithdrawal = true;
    }
  }
  let dismissalWithdrawal = false;
  for (const item of automatedAuthorHandoff ? await timeline() : []) {
    if (item.event !== 'review_dismissed' || item.created_at <= boundary
        || item.dismissed_review?.state?.toUpperCase() !== 'CHANGES_REQUESTED') continue;
    const dismissed = reviews.find(review => review.id === item.dismissed_review.review_id);
    // REST preserves the dismissed review's original submission time. An
    // unrelated approval dismissal cannot withdraw the active blocking request.
    if (!dismissed || dismissed.submitted_at > boundary) continue;
    const previous = reviews.filter(review => review.user.login === dismissed.user.login
      && ['APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'].includes(review.state)
      && review.submitted_at <= boundary).at(-1);
    if (previous?.id === dismissed.id && await canDecide(dismissed.user.login)) {
      dismissalWithdrawal = true;
    }
  }
  const replyNeedsVerification = authorReplies.length > 0;
  if (state && !fresh.length && !approvalWithdrawal && !dismissalWithdrawal
      && !(state === 'status/awaiting-author' && replyNeedsVerification)) return;
  if (unanswered) {
    await setStatus('status/awaiting-author');
  } else if (state === READY) {
    if (fresh.some(review => ['COMMENTED', 'CHANGES_REQUESTED'].includes(review.state))) {
      await setStatus('status/awaiting-maintainer');
    }
  } else if (state === 'status/awaiting-author') {
    if (replyNeedsVerification || approvalWithdrawal || dismissalWithdrawal) {
      await setStatus('status/awaiting-maintainer');
    }
  } else if (currentReviews.length) {
    await setStatus('status/awaiting-maintainer');
  } else if (!state) {
    await setStatus('status/ready-for-review');
  }
}

module.exports = { collect, sync };
