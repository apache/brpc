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
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const { createHash } = require('node:crypto');

const BOT = 'github-actions[bot]';
const BOT_GRAPHQL_LOGINS = ['github-actions', BOT];
const LABEL_WORKFLOW = '.github/workflows/pr-label-signal.yml';
const ACTIVITY_WORKFLOW = '.github/workflows/pr-review-signal.yml';
const LABEL_SIGNAL = /^PR label #(\d+) (status\/(?:ready-to-merge|review-in-progress)) sha=([0-9a-f]{40}) at=(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)$/;
const REVIEWABLE = 'status/ready-for-review';
const PROGRESS = 'status/review-in-progress';
const AUTHOR = 'status/awaiting-author';
const MAINTAINER = 'status/awaiting-maintainer';
const READY = 'status/ready-to-merge';
const BLOCKED = 'status/blocked';
const STATUS = [REVIEWABLE, PROGRESS, AUTHOR, MAINTAINER, READY, BLOCKED];
const TRACKER = /^<!-- pr-status-label:ready-to-merge sha=([0-9a-f]{40})(?: label=(\d+))? -->$/;
const PROGRESS_RECORD = /^<!-- pr-status-label:review-in-progress sha=([0-9a-f]{40}) label=(\d+) -->$/;
const WARNING = '<!-- pr-status-label -->';
const SIGNAL_EVENTS = ['pull_request'];
const REVIEW_STATES = ['COMMENTED', 'APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'];
const FORMAL_STATES = ['APPROVED', 'CHANGES_REQUESTED', 'DISMISSED'];

const ACTIVE_STATUS = STATUS.filter(name => name !== BLOCKED);
const statusOf = pr => pr.labels.map(label => label.name)
  .filter(name => STATUS.includes(name)).sort();
const active = pr => pr.state === 'open' && !pr.draft;
const unchanged = (a, b) => a.head.sha === b.head.sha && a.state === b.state
  && a.draft === b.draft && statusOf(a).join() === statusOf(b).join();
const SCHEDULE_BATCH_LIMIT = 10;
const SCHEDULE_CLEANUP_LIMIT = 5;
const SCHEDULE_INTERVAL_MS = 4 * 3600 * 1000;
const RECENT_SCHEDULE_CRON = '7 * * * *';
const READY_SCHEDULE_CRON = '17 */4 * * *';
const RECENT_SCHEDULE_INTERVAL_MS = 3600 * 1000;
const RECENT_HALF_QUOTA = Math.floor(SCHEDULE_BATCH_LIMIT / 2);
const numberOf = value => /^\d+$/.test(String(value || '')) && Number(value) > 0
  && Number.isSafeInteger(Number(value)) ? Number(value) : null;

function buildThreadReviewLookup(threadReplies, authorLogin) {
  const byId = new Map(threadReplies.map(comment => [comment.id, comment]));
  const rootIdOf = comment => {
    const visited = new Set([comment.id]);
    let root = comment;
    while (root.in_reply_to_id) {
      if (visited.has(root.in_reply_to_id)) return null;
      visited.add(root.in_reply_to_id);
      root = byId.get(root.in_reply_to_id);
      if (!root) return null;
    }
    return root.id;
  };
  const ancestorCommentsOf = reply => {
    const visited = new Set([reply.id]);
    const ancestors = [];
    let current = reply;
    while (current.in_reply_to_id) {
      if (visited.has(current.in_reply_to_id)) break;
      visited.add(current.in_reply_to_id);
      current = byId.get(current.in_reply_to_id);
      if (!current) break;
      ancestors.push(current);
    }
    return ancestors;
  };
  const commentBeforeReply = (comment, reply) => {
    if (!comment.created_at || !reply.created_at) return false;
    if (comment.created_at < reply.created_at) return true;
    if (comment.created_at > reply.created_at) return false;
    return Number.isInteger(comment.id) && Number.isInteger(reply.id) && comment.id < reply.id;
  };
  const byRoot = new Map();
  for (const comment of threadReplies) {
    const rootId = rootIdOf(comment);
    if (!rootId) continue;
    if (!byRoot.has(rootId)) byRoot.set(rootId, []);
    byRoot.get(rootId).push(comment);
  }
  return reply => {
    const reviewIds = new Set();
    const directReviewIds = new Set();
    if (!reply.in_reply_to_id) return { reviewIds, directReviewIds };
    const rootId = rootIdOf(reply);
    if (!rootId) return { reviewIds, directReviewIds };
    for (const comment of ancestorCommentsOf(reply)) {
      if (!comment.pull_request_review_id) continue;
      if (authorLogin && comment.user?.login === authorLogin) continue;
      if (!comment.created_at || commentBeforeReply(comment, reply)) {
        reviewIds.add(comment.pull_request_review_id);
        directReviewIds.add(comment.pull_request_review_id);
      }
    }
    for (const comment of byRoot.get(rootId) || []) {
      if (!comment.pull_request_review_id) continue;
      if (authorLogin && comment.user?.login === authorLogin) continue;
      if (commentBeforeReply(comment, reply)) {
        reviewIds.add(comment.pull_request_review_id);
      }
    }
    return { reviewIds, directReviewIds };
  };
}

const replyKey = reply => `${reply.thread ? 't' : reply.submitted_at ? 'r' : 'c'}:${reply.id ?? reply.created_at}`;
const dismissalKey = item => `${item.id ?? ''}:${item.created_at || ''}:${item.dismissed_review?.review_id ?? ''}`;
const MAX_RECHECK_DEPTH = 3;
const MAX_LABEL_EVENT_READS = 3;

function replayHandoffHistory(timelineEvents, handoff) {
  const handoffIndex = handoff
    ? timelineEvents.findIndex(item => item.event === 'labeled' && item.id === handoff.id)
    : -1;
  const beforeHandoff = item => (!handoff
    || (item.created_at || '') < (handoff.created_at || '')
    || (item.created_at === handoff.created_at && (item.id || 0) < (handoff.id || 0)));
  const preservesBoundary = (swap, next) => {
    if (!swap?.boundary) return false;
    if (swap.actor === BOT) return true;
    if (!next) return false;
    const nextMs = Date.parse(next.created_at);
    const removedMs = Date.parse(swap.removedAt);
    return !Number.isNaN(nextMs) && !Number.isNaN(removedMs)
      && nextMs - removedMs <= 60000
      && Boolean(next.actor?.login && swap.actor === next.actor.login);
  };
  const activeLabels = new Map();
  let isClosed = false;
  let isDraft = false;
  let carriedBoundary = null;
  let pendingSwap = null;
  const limit = handoffIndex >= 0 ? handoffIndex : timelineEvents.length;
  for (let i = 0; i < limit; i++) {
    const item = timelineEvents[i];
    if (handoffIndex < 0 && handoff?.created_at && item.created_at && !beforeHandoff(item)) continue;
    if (item.event === 'closed') {
      isClosed = true;
      carriedBoundary = null;
      pendingSwap = null;
    } else if (item.event === 'reopened') {
      isClosed = false;
    } else if (item.event === 'convert_to_draft') {
      isDraft = true;
      carriedBoundary = null;
      pendingSwap = null;
    } else if (item.event === 'ready_for_review') {
      isDraft = false;
    } else if (item.event === 'labeled' && STATUS.includes(item.label?.name)) {
      const name = item.label.name;
      if (pendingSwap) {
        carriedBoundary = preservesBoundary(pendingSwap, item) ? pendingSwap.boundary : null;
        pendingSwap = null;
      }
      activeLabels.set(name, { item, index: i, previousBoundary: carriedBoundary });
      if (name === BLOCKED) {
        carriedBoundary = null;
      } else if (!isClosed && !isDraft && name !== AUTHOR && item.actor?.login !== BOT) {
        carriedBoundary = item;
      }
    } else if (item.event === 'unlabeled' && STATUS.includes(item.label?.name)) {
      const removed = activeLabels.get(item.label.name);
      activeLabels.delete(item.label.name);
      // Undoing an intermediate conflicting label must also repair the saved
      // boundary of a later conflict, rather than restoring the undone label.
      if (removed && [...activeLabels.values()].some(entry => entry.index < removed.index)) {
        for (const entry of activeLabels.values()) {
          if (entry.previousBoundary?.id === removed.item.id) {
            entry.previousBoundary = removed.previousBoundary;
          }
        }
      }
      if (removed && !activeLabels.size && !isClosed && !isDraft) {
        pendingSwap = { boundary: carriedBoundary, removedAt: item.created_at,
          actor: item.actor?.login, source: removed.item };
        carriedBoundary = null;
      } else if (removed && carriedBoundary && removed.item.id === carriedBoundary.id) {
        const hasNewerActive = [...activeLabels.values()].some(entry => entry.index > removed.index);
        if (!hasNewerActive) carriedBoundary = removed.previousBoundary;
      }
    }
  }
  if (!handoff) {
    const pendingBotSwap = pendingSwap?.actor === BOT;
    return { boundary: pendingBotSwap ? pendingSwap.boundary : null, pendingBotSwap,
      source: pendingBotSwap ? pendingSwap.source : null };
  }
  if (pendingSwap) {
    return { boundary: preservesBoundary(pendingSwap, handoff) ? pendingSwap.boundary : null, pendingBotSwap: false };
  }
  return { boundary: carriedBoundary, pendingBotSwap: false };
}

function hasUnansweredRequest(requests, allAuthorReplies, trustedFormalReviews, headSha,
  dismissedAt = new Map(), parentsBySha = null) {
  const stateAt = (review, at) => (review.state === 'DISMISSED' && dismissedAt.get(review.id) > at
    ? 'CHANGES_REQUESTED' : review.state);
  const replies = [...allAuthorReplies]
    .sort((a, b) => a.created_at.localeCompare(b.created_at) || (a.id || 0) - (b.id || 0));
  const answered = new Set();
  for (const reply of replies) {
    if (reply.thread) {
      for (const review of trustedFormalReviews) {
        const afterReview = reply.created_at > review.submitted_at
          ? reply.reviewIds.has(review.id)
          : reply.created_at === review.submitted_at
            && Boolean(reply.directReviewIds?.has(review.id));
        if (stateAt(review, reply.created_at) === 'CHANGES_REQUESTED' && afterReview) {
          answered.add(review.id);
        }
      }
    } else {
      const priorReviews = trustedFormalReviews
        .filter(review => review.submitted_at < reply.created_at)
        .map(review => ({ ...review, state: stateAt(review, reply.created_at) }));
      const atReply = latestFormalOpinions(priorReviews, headSha, parentsBySha);
      const pending = [...atReply.values()].filter(review =>
        review.state === 'CHANGES_REQUESTED' && !answered.has(review.id));
      if (pending.length === 1) answered.add(pending[0].id);
    }
  }
  return requests.some(review => !answered.has(review.id));
}

function isCommitAncestor(ancestorSha, descendantSha, parentsBySha) {
  if (!ancestorSha || !descendantSha || !parentsBySha?.has(descendantSha)) return false;
  if (ancestorSha === descendantSha) return true;
  const visited = new Set([descendantSha]);
  const stack = [descendantSha];
  while (stack.length) {
    const sha = stack.pop();
    for (const parentSha of parentsBySha.get(sha) || []) {
      if (parentSha === ancestorSha) return true;
      if (!visited.has(parentSha) && parentsBySha.has(parentSha)) {
        visited.add(parentSha);
        stack.push(parentSha);
      }
    }
  }
  return false;
}

function formalReviewSupersedes(prev, review, headSha, parentsBySha) {
  if (!prev) return true;
  if (review.commit_id === headSha) return true;
  if (prev.commit_id === headSha) return false;
  if (review.commit_id && prev.commit_id && review.commit_id !== prev.commit_id) {
    if (isCommitAncestor(review.commit_id, prev.commit_id, parentsBySha)) return false;
  }
  if (['APPROVED', 'DISMISSED'].includes(review.state) && prev.state === 'CHANGES_REQUESTED'
      && (!review.commit_id || review.commit_id !== prev.commit_id)) {
    return isCommitAncestor(prev.commit_id, review.commit_id, parentsBySha);
  }
  return true;
}

function latestFormalOpinions(reviews, headSha, parentsBySha = null) {
  const opinions = new Map();
  for (const review of reviews) {
    if (!FORMAL_STATES.includes(review.state)) continue;
    const prev = opinions.get(review.user.login);
    if (!formalReviewSupersedes(prev, review, headSha, parentsBySha)) continue;
    opinions.set(review.user.login, review);
  }
  return opinions;
}

async function resolveWorkflowRunPrs({ github, context }) {
  const { owner, repo } = context.repo;
  const event = context.payload;
  const run = event.workflow_run;
  // Relay code and titles can be changed by a fork. Only GitHub-owned run
  // associations select PRs; the receiver reconciles API history, not a title.
  // Note: GitHub overwrites workflow_run.name with evaluated run-name, so
  // identify signal workflows by their GitHub-owned workflow_run.path.
  const isLabelSignal = run.path === LABEL_WORKFLOW;
  if (run.conclusion === 'skipped'
      && [LABEL_WORKFLOW, ACTIVITY_WORKFLOW].includes(run.path)) return [];
  if (!SIGNAL_EVENTS.includes(run.event)) return [];
  if (isLabelSignal && run.event !== 'pull_request') return [];
  const sameRepo = pr => pr.base?.repo?.full_name
    ? pr.base.repo.full_name === `${owner}/${repo}`
    : pr.base?.repo?.id && pr.base.repo.id === event.repository?.id;
  const prHasCommit = async (prNumber, sha) => {
    try {
      const commits = await github.paginate(github.rest.pulls.listCommits, {
        owner, repo, pull_number: prNumber, per_page: 100,
      });
      return commits.some(commit => commit.sha === sha);
    } catch (error) {
      if (error.status === 404) return false;
      throw error;
    }
  };
  const directPrs = run.pull_requests?.length ? run.pull_requests.filter(sameRepo) : [];
  let prs = [...directPrs];
  if (!directPrs.length && run.head_sha) {
    try {
      prs.push(...(await github.paginate(github.rest.repos.listPullRequestsAssociatedWithCommit, {
        owner, repo, commit_sha: run.head_sha, per_page: 100,
      })).filter(sameRepo));
    } catch (error) {
      if (![404, 422].includes(error.status)) throw error;
    }
  }
  const headOwner = run.head_repository?.owner?.login
    || run.head_repository?.full_name?.split('/')[0];
  // Even when commit association matches an older merged PR (e.g. backporting
  // an existing commit to a release branch), also check the run's source branch.
  if (!directPrs.length && headOwner && run.head_branch) {
    const byHead = await github.paginate(github.rest.pulls.list, {
      owner, repo, state: 'all', head: `${headOwner}:${run.head_branch}`, per_page: 100,
    });
    const exact = byHead.filter(pr => pr.head?.sha === run.head_sha);
    prs.push(...exact);
    if (!exact.length && run.head_sha) {
      for (const candidate of byHead.filter(pr => pr.state === 'open')) {
        if (await prHasCommit(candidate.number, run.head_sha)) prs.push(candidate);
      }
    }
  }
  if (!prs.length && run.head_sha) {
    prs = (await github.paginate(github.rest.pulls.list, {
      owner, repo, state: 'open', per_page: 100,
    })).filter(pr => pr.head?.sha === run.head_sha);
  }
  if (!prs.length && run.head_sha && !isLabelSignal
      && github.rest.search?.issuesAndPullRequests) {
    const { data } = await github.rest.search.issuesAndPullRequests({
      q: `repo:${owner}/${repo} is:pr ${run.head_sha}`, per_page: 5,
    });
    for (const item of data.items || []) {
      try {
        const { data: candidate } = await github.rest.pulls.get({
          owner, repo, pull_number: item.number,
        });
        if (!sameRepo(candidate)) continue;
        if (candidate.head?.sha === run.head_sha
            || await prHasCommit(candidate.number, run.head_sha)) {
          prs.push(candidate);
        }
      } catch (error) {
        if (error.status !== 404) throw error;
      }
    }
  }
  return [...new Set(prs.map(pr => pr.number))];
}

async function collect({ github, context, now = Date.now() }) {
  const event = context.payload;
  // Scheduled sweeps avoid full-backlog scans:
  // - Hourly recent-activity sweep checks recently updated active labeled PRs
  //   (reconciling reviews and review-thread replies without fork review triggers).
  // - 4-hour targeted sweep checks open ready-to-merge PRs (for base-branch
  //   conflicts or expired confirmation grace) and inactive labeled PRs.
  if (context.eventName === 'schedule') {
    const { owner, repo } = context.repo;
    if (event.schedule === RECENT_SCHEDULE_CRON) {
      // Partition updates by fixed 1-hour UTC buckets so newly updated PRs
      // cannot shift or starve expiring candidates from earlier hours:
      // - currentHour - 2 (expiring): scanned descending (tail first), guaranteed >= 5 slots
      // - currentHour - 1 (previous), then currentHour: scanned ascending, sharing remaining slots
      // - bot-handoff-only updates (updatedAt === last bot status label): lowest priority
      //   so labels written by an earlier sweep cannot displace expiring unprocessed PRs.
      const currentHour = Math.floor(now / RECENT_SCHEDULE_INTERVAL_MS);
      const cutoff = (currentHour - 2) * RECENT_SCHEDULE_INTERVAL_MS;
      const seen = new Map();
      let cursor = null;
      do {
        const data = await github.graphql(`
          query($owner:String!, $repo:String!, $active:[String!], $cursor:String) {
            repository(owner:$owner, name:$repo) {
              pullRequests(states:OPEN, labels:$active, first:100, after:$cursor,
                orderBy:{field:UPDATED_AT, direction:DESC}) {
                nodes {
                  number isDraft updatedAt
                  timelineItems(last:1, itemTypes:[LABELED_EVENT]) {
                    nodes { ... on LabeledEvent { createdAt actor { login } label { name } } }
                  }
                }
                pageInfo { hasNextPage endCursor }
              }
            }
          }`, { owner, repo, active: ACTIVE_STATUS, cursor });
        const page = data?.repository?.pullRequests;
        let reachedOlder = false;
        for (const pr of page?.nodes || []) {
          const updatedMs = Date.parse(pr.updatedAt);
          if (!Number.isNaN(updatedMs) && updatedMs < cutoff) {
            reachedOlder = true;
            break;
          }
          if (!pr.isDraft && !Number.isNaN(updatedMs) && !seen.has(pr.number)) {
            const lastLabel = pr.timelineItems?.nodes?.[0];
            const labeledMs = Date.parse(lastLabel?.createdAt);
            const botOnly = Boolean(lastLabel
              && STATUS.includes(lastLabel.label?.name)
              && BOT_GRAPHQL_LOGINS.includes(lastLabel.actor?.login)
              && !Number.isNaN(labeledMs)
              && labeledMs >= updatedMs);
            seen.set(pr.number, { updatedMs, botOnly });
          }
        }
        cursor = !reachedOlder && page?.pageInfo?.hasNextPage ? page.pageInfo.endCursor : null;
      } while (cursor);
      const expiring = [];
      const previous = [];
      const current = [];
      const botOnly = [];
      for (const [number, entry] of seen.entries()) {
        if (entry.botOnly) {
          botOnly.push(number);
          continue;
        }
        const bucket = Math.floor(entry.updatedMs / RECENT_SCHEDULE_INTERVAL_MS);
        if (bucket === currentHour - 2) expiring.push(number);
        else if (bucket === currentHour - 1) previous.push(number);
        else current.push(number);
      }
      expiring.sort((a, b) => b - a);
      previous.sort((a, b) => a - b);
      current.sort((a, b) => a - b);
      botOnly.sort((a, b) => a - b);
      const expiringQuota = Math.min(expiring.length,
        Math.max(RECENT_HALF_QUOTA, SCHEDULE_BATCH_LIMIT - previous.length));
      const previousQuota = Math.min(previous.length,
        SCHEDULE_BATCH_LIMIT - expiringQuota);
      const currentQuota = Math.min(current.length,
        SCHEDULE_BATCH_LIMIT - expiringQuota - previousQuota);
      const botQuota = Math.min(botOnly.length,
        SCHEDULE_BATCH_LIMIT - expiringQuota - previousQuota - currentQuota);
      return [
        ...expiring.slice(0, expiringQuota),
        ...previous.slice(0, previousQuota),
        ...current.slice(0, currentQuota),
        ...botOnly.slice(0, botQuota),
      ];
    }
    if (event.schedule && event.schedule !== READY_SCHEDULE_CRON) return [];
    const closedData = await github.graphql(`
      query($owner:String!, $repo:String!, $all:[String!]) {
        repository(owner:$owner, name:$repo) {
          pullRequests(states:[CLOSED, MERGED], labels:$all, first:${SCHEDULE_CLEANUP_LIMIT},
            orderBy:{field:UPDATED_AT, direction:DESC}) {
            nodes { number }
          }
        }
      }`, { owner, repo, all: STATUS });
    const closed = (closedData?.repository?.pullRequests?.nodes || [])
      .map(pr => pr.number).sort((a, b) => a - b);
    // Conflicted PRs may not emit a pull_request workflow when made draft.
    // Query only enrolled PRs, and share the existing cleanup quota with closed
    // PRs. Rotate the combined list so neither kind always consumes the quota.
    const drafts = [];
    let draftCursor = null;
    do {
      const { repository: { pullRequests: page } } = await github.graphql(`
        query($owner:String!, $repo:String!, $all:[String!], $cursor:String) {
          repository(owner:$owner,name:$repo) {
            pullRequests(states:OPEN, labels:$all, first:100, after:$cursor) {
              nodes { number isDraft }
              pageInfo { hasNextPage endCursor }
            }
          }
        }`, { owner, repo, all: STATUS, cursor: draftCursor });
      drafts.push(...page.nodes.filter(pr => pr.isDraft).map(pr => pr.number));
      draftCursor = page.pageInfo.hasNextPage ? page.pageInfo.endCursor : null;
    } while (draftCursor);
    const cleanupCandidates = [...new Set([...closed, ...drafts])].sort((a, b) => a - b);
    const cleanupStart = cleanupCandidates.length
      ? (Math.floor(now / SCHEDULE_INTERVAL_MS) * SCHEDULE_CLEANUP_LIMIT) % cleanupCandidates.length : 0;
    const cleanup = [...cleanupCandidates.slice(cleanupStart), ...cleanupCandidates.slice(0, cleanupStart)]
      .slice(0, SCHEDULE_CLEANUP_LIMIT);
    const ready = [];
    let cursor = null;
    do {
      const data = await github.graphql(`
        query($owner:String!, $repo:String!, $ready:[String!], $cursor:String) {
          repository(owner:$owner, name:$repo) {
            pullRequests(states:OPEN, labels:$ready, first:100, after:$cursor,
              orderBy:{field:UPDATED_AT, direction:DESC}) {
              nodes { number isDraft }
              pageInfo { hasNextPage endCursor }
            }
          }
        }`, { owner, repo, ready: [READY], cursor });
      const page = data?.repository?.pullRequests;
      ready.push(...(page?.nodes || []).filter(pr => !pr.isDraft).map(pr => pr.number));
      cursor = page?.pageInfo?.hasNextPage ? page.pageInfo.endCursor : null;
    } while (cursor);
    const uniqueReady = [...new Set(ready)].sort((a, b) => a - b);
    const openBudget = Math.max(0, SCHEDULE_BATCH_LIMIT - cleanup.length);
    let readyBatch = uniqueReady;
    if (uniqueReady.length > openBudget) {
      // Cleanup volume changes the batch size, never the rotation stride.
      // The stride cannot exceed the minimum guaranteed ready capacity.
      const stride = SCHEDULE_BATCH_LIMIT - SCHEDULE_CLEANUP_LIMIT;
      const start = (Math.floor(now / SCHEDULE_INTERVAL_MS) * stride) % uniqueReady.length;
      readyBatch = [...uniqueReady.slice(start), ...uniqueReady.slice(0, start)].slice(0, openBudget);
    }
    return [...new Set([...cleanup, ...readyBatch])];
  }
  if (context.eventName === 'issue_comment') {
    return event.issue.pull_request ? [event.issue.number] : [];
  }
  if (context.eventName === 'workflow_run') {
    return resolveWorkflowRunPrs({ github, context });
  }
  if (SIGNAL_EVENTS.includes(context.eventName) && event.pull_request) {
    return [event.pull_request.number];
  }
  const requested = context.eventName === 'workflow_dispatch' ? event.inputs?.pr_number : null;
  if (requested) {
    const number = numberOf(requested);
    if (!number) throw new Error('pr_number must be a positive integer');
    return [number];
  }
  // Full historical backlog scans are disabled in code as well as in workflow YAML.
  return [];
}

function createPermissionChecker(github, owner, repo) {
  const cache = new Map();
  return async username => {
    if (!username) return false;
    if (cache.has(username)) return cache.get(username);
    try {
      const { data } = await github.rest.repos.getCollaboratorPermissionLevel({
        owner, repo, username,
      });
      const allowed = ['write', 'maintain', 'admin'].includes(data.permission);
      cache.set(username, allowed);
      return allowed;
    } catch (error) {
      if (error.status === 404) {
        cache.set(username, false);
        return false;
      }
      throw error;
    }
  };
}

// Label snapshots may be consumed only if GitHub executed this trusted
// default-branch signal definition. Either the triggering head already carries
// the exact blob, or the PR did not alter the workflow relative to its merge
// base with a base branch carrying it. No PR code or artifact is executed.
async function verifySignalDefinition({ github, owner, repo, pr, run, defaultBranch }) {
  const blobSha = async ref => {
    try {
      const { data } = await github.rest.repos.getContent({ owner, repo,
        path: LABEL_WORKFLOW, ref });
      return data.type === 'file' ? data.sha : undefined;
    } catch (error) {
      if (error.status !== 404) throw error;
      return null;
    }
  };
  const content = readFileSync(join(__dirname, '../workflows/pr-label-signal.yml'));
  const expected = createHash('sha1').update(`blob ${content.length}\0`).update(content).digest('hex');
  const baseRef = pr.base?.ref || defaultBranch;
  if (!baseRef) return false;
  if ((!defaultBranch || baseRef !== defaultBranch)
      && await blobSha(pr.base?.sha || baseRef) !== expected) return false;
  if (run.created_at && github.rest.repos.listCommits) {
    try {
      const { data } = await github.rest.repos.listCommits({
        owner, repo, sha: baseRef, path: LABEL_WORKFLOW, until: run.created_at, per_page: 1,
      });
      if (!data?.length || await blobSha(data[0].sha) !== expected) return false;
    } catch (error) {
      if (error.status !== 404) throw error;
      return false;
    }
  }
  const headBlob = await blobSha(run.head_sha);
  if (headBlob === expected) return true;
  if (headBlob === undefined) return false;
  let mergeBase;
  try {
    const { data } = await github.rest.repos.compareCommitsWithBasehead({
      owner, repo, basehead: `${baseRef}...${run.head_sha}`, per_page: 1,
    });
    mergeBase = data.merge_base_commit?.sha;
  } catch (error) {
    if (error.status !== 404) throw error;
    return false;
  }
  return Boolean(mergeBase) && (await blobSha(mergeBase)) === headBlob;
}

// Read conditions without writing labels: review classification and merge
// constraints must produce one decision, with unanswered feedback first.
async function checkMergeReadiness({ github, owner, repo, number, headSha, baseName }) {
  const { repository: { pullRequest: merge } } = await github.graphql(`
    query($owner:String!, $repo:String!, $number:Int!) {
      repository(owner:$owner,name:$repo) { pullRequest(number:$number) {
        headRefOid baseRef { name target { oid } } reviewDecision mergeStateStatus
        potentialMergeCommit { oid statusCheckRollup { contexts(first:1) { totalCount } } }
      } }
    }`, { owner, repo, number });
  if (merge.headRefOid !== headSha) return { status: 'head-changed' };
  // PR base SHAs can lag the branch even when REST and GraphQL agree.
  const baseTip = merge.baseRef?.target?.oid;
  if (!baseTip || merge.baseRef.name !== baseName) {
    return { status: 'base-changed' };
  }
  // GitHub evaluates test-merge checks when that commit has any statuses;
  // otherwise the head is the source of required checks.
  const checkSha = merge.potentialMergeCommit?.statusCheckRollup?.contexts?.totalCount > 0
    ? merge.potentialMergeCommit.oid : headSha;
  let cursor = null;
  let notPassing = false;
  do {
    const data = await github.graphql(`
      query($owner:String!, $repo:String!, $number:Int!, $sha:GitObjectID!, $cursor:String) {
        repository(owner:$owner,name:$repo) { object(oid:$sha) { ... on Commit {
          statusCheckRollup { contexts(first:100,after:$cursor) {
            pageInfo { hasNextPage endCursor }
            nodes {
              ... on CheckRun { isRequired(pullRequestNumber:$number) status conclusion }
              ... on StatusContext { isRequired(pullRequestNumber:$number) state }
            }
          } }
        } } }
      }`, { owner, repo, number, sha: checkSha, cursor });
    if (!data.repository.object) return { status: 'checked', baseTip, passing: false };
    const checks = data.repository.object.statusCheckRollup?.contexts;
    notPassing ||= checks?.nodes.some(check => check.isRequired &&
      (check.status ? check.status !== 'COMPLETED'
        || !['SUCCESS', 'NEUTRAL', 'SKIPPED'].includes(check.conclusion)
        : check.state !== 'SUCCESS'));
    cursor = checks?.pageInfo.hasNextPage ? checks.pageInfo.endCursor : null;
  } while (cursor);
  // GitHub only reports BEHIND when branch protection or a ruleset requires an
  // up-to-date branch; non-strict out-of-date PRs report CLEAN or UNSTABLE.
  return { status: 'checked', baseTip, passing: !(notPassing
    || ['CHANGES_REQUESTED', 'REVIEW_REQUIRED'].includes(merge.reviewDecision)
    || ['BEHIND', 'BLOCKED', 'DIRTY', 'DRAFT', 'UNKNOWN'].includes(merge.mergeStateStatus)) };
}

function decideNextStatus({
  state, superseded, needsMaintainer, fresh, activeCurrentReviews,
  unanswered, replyNeedsVerification, approvalWithdrawal, dismissalWithdrawal,
}) {
  if (state && !superseded && !needsMaintainer && !fresh.length
      && !(state !== AUTHOR && unanswered)
      && !approvalWithdrawal && !dismissalWithdrawal
      && !(state === AUTHOR && replyNeedsVerification)) return null;
  if (unanswered) return AUTHOR;
  if (superseded) return activeCurrentReviews.length ? MAINTAINER : REVIEWABLE;
  if (state === READY) {
    return needsMaintainer || fresh.some(review => ['COMMENTED', 'CHANGES_REQUESTED'].includes(review.state))
      ? MAINTAINER : null;
  }
  if (state === AUTHOR) {
    return replyNeedsVerification || approvalWithdrawal || dismissalWithdrawal
      ? MAINTAINER : null;
  }
  if (activeCurrentReviews.length) return MAINTAINER;
  return !state ? REVIEWABLE : null;
}

async function sync({
  github, context, core, number, now = Date.now(),
  _expected = null, _depth = 0, _racingReviews = null, _racingReplies = null, _racingDismissals = null,
}) {
  if (!numberOf(number)) throw new Error('Invalid PR number');
  const { owner, repo } = context.repo;
  const args = { owner, repo, issue_number: number };
  const event = context.payload;
  // Reject already-queued untargeted manual dispatch matrix jobs.
  if (context.eventName === 'workflow_dispatch'
      && numberOf(event.inputs?.pr_number) !== number) return;
  const canDecide = createPermissionChecker(github, owner, repo);
  const readPr = async () => (await github.rest.pulls.get({
    owner, repo, pull_number: number,
  })).data;
  const comments = () => github.paginate(github.rest.issues.listComments,
    { ...args, per_page: 100 });
  let history;
  const timeline = (fresh = false) => {
    if (fresh || !history) {
      history = github.paginate(github.rest.issues.listEventsForTimeline,
        { ...args, per_page: 100 });
    }
    return history;
  };
  const latestLabel = async (name, fresh = false) => (await timeline(fresh)).filter(item =>
    item.event === 'labeled' && item.label?.name === name).sort((a, b) =>
    (b.created_at || '').localeCompare(a.created_at || '') || b.id - a.id)[0];
  const markerComments = async pattern => (await comments()).filter(comment =>
    comment.user?.login === BOT && pattern.test(comment.body.trim()));
  const deleteMarkers = async pattern => {
    for (const comment of await markerComments(pattern)) {
      await github.rest.issues.deleteComment({ owner, repo, comment_id: comment.id });
    }
  };
  const upsertMarker = async (pattern, kind, sha, labelId) => {
    if (!/^[0-9a-f]{40}$/.test(sha || '')) throw new Error('Invalid head SHA');
    if (!numberOf(labelId)) throw new Error('Invalid label event ID');
    const existing = await markerComments(pattern);
    // Never overwrite a confirmed SHA already bound to the same label event ID.
    if (existing.some(comment => {
      const match = pattern.exec(comment.body.trim());
      return Number(match?.[2]) === labelId && match[1] !== sha;
    })) return;
    const body = `<!-- pr-status-label:${kind} sha=${sha} label=${labelId} -->`;
    if (existing.length === 1 && existing[0].body.trim() === body) return;
    if (existing.length) {
      await github.rest.issues.updateComment({ owner, repo, comment_id: existing[0].id, body });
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
  // Ready/cleanup scheduled sweeps only recheck ready-to-merge PRs, clean up
  // inactive PRs, and repair unlabeled PRs only after an interrupted bot swap.
  // Recent-activity scheduled sweeps reconcile all active labeled PRs; unlabeled
  // jobs are still checked against swap history below.
  if (context.eventName === 'schedule' && !_expected
      && event.schedule !== RECENT_SCHEDULE_CRON
      && active(pr) && statusOf(pr).length && !statusOf(pr).includes(READY)) return;
  if (!active(pr)) {
    for (let attempt = 0; attempt < 3; attempt++) {
      const latest = await readPr();
      if (active(latest)) return;
      const labels = statusOf(latest);
      if (!labels.length) {
        await deleteMarkers(TRACKER);
        await deleteMarkers(PROGRESS_RECORD);
        return;
      }
      for (const name of labels) await remove(name);
    }
    return;
  }

  const run = context.eventName === 'workflow_run' ? event.workflow_run : null;
  let verifiedDefinition;
  const latestApplication = async name => {
    if (run?.path !== LABEL_WORKFLOW || run.event !== 'pull_request'
        || !statusOf(pr).includes(name)) return null;
    const snapshot = LABEL_SIGNAL.exec(run.display_title || run.name || '');
    if (!snapshot || Number(snapshot[1]) !== number || snapshot[2] !== name
        || snapshot[3] !== run.head_sha
        || !(await collect({ github, context })).includes(number)) return null;
    if (verifiedDefinition === undefined) {
      verifiedDefinition = await verifySignalDefinition({
        github, owner, repo, pr, run, defaultBranch: event.repository?.default_branch,
      });
    }
    if (!verifiedDefinition) return null;
    const label = await latestLabel(name);
    const matches = (await timeline()).filter(item => {
      if (item.event !== 'labeled' || item.label?.name !== name) return false;
      if (!item.actor?.login || item.actor.login !== run.actor?.login) return false;
      const lag = Date.parse(snapshot[4]) - Date.parse(item.created_at);
      return lag >= 0 && lag <= 5000;
    });
    if (!label || matches.length !== 1 || matches[0].id !== label.id
        || (name === READY && !await canDecide(label.actor.login))) return null;
    return { label, sha: snapshot[3] };
  };
  if (!_expected) {
    for (const [name, pattern, kind] of [
      [READY, TRACKER, 'ready-to-merge'],
      [PROGRESS, PROGRESS_RECORD, 'review-in-progress'],
    ]) {
      const applied = await latestApplication(name);
      if (applied && unchanged(pr, await readPr())) {
        await upsertMarker(pattern, kind, applied.sha, applied.label.id);
      }
    }
  }

  const current = statusOf(pr);
  if (current.length > 1) {
    if (_expected || !unchanged(pr, await readPr())) return;
    if (!(await comments()).some(comment => comment.user?.login === BOT
        && comment.body.startsWith(WARNING))) {
      await github.rest.issues.createComment({ ...args, body: `${WARNING}\n`
        + 'Multiple workflow states are set. A maintainer should retain the one '
        + `pending action: ${current.join(', ')}.` });
    }
    return;
  }

  const state = current[0];
  if (state === BLOCKED) return; // Only its owner can interpret the unblock condition.
  const handoff = await latestLabel(state);
  if (_expected && (pr.head.sha !== _expected.headSha
      || state !== _expected.state || handoff?.id !== _expected.handoffId)) return;
  let preReadAt = new Date(now).toISOString();
  let recoveredMarkerPattern = null;
  const warnManualRecovery = (reason, appliedState, writtenInfo = null) => (core.warning || core.info)(
    `PR #${number}: post-write recheck ${reason} after applying ${appliedState}`
    + (writtenInfo
      ? ` (label=${writtenInfo.handoffId}) for window [${preReadAt}, ${writtenInfo.createdAt}]. `
      : ` (window starting ${preReadAt}). `)
    + 'Rerunning this job will not recover activity from that window because the new '
    + 'label timestamp is now the cutoff; inspect the PR manually and adjust its status label if needed.'
  );
  const setStatus = async (next, expectedBase = null) => {
    if (state === next) return null;
    const beforeRemove = await readPr();
    if (!unchanged(pr, beforeRemove)) return null;
    if (state && handoff && (await latestLabel(state, true))?.id !== handoff.id) return null;
    if (expectedBase) {
      const { repository: { pullRequest: latest } } = await github.graphql(`
        query($owner:String!, $repo:String!, $number:Int!) {
          repository(owner:$owner,name:$repo) { pullRequest(number:$number) {
            headRefOid baseRef { name target { oid } }
          } }
        }`, { owner, repo, number });
      if (latest?.headRefOid !== pr.head.sha || latest.baseRef?.name !== pr.base.ref
          || latest.baseRef?.target?.oid !== expectedBase) return null;
    }
    for (const name of current) await remove(name);
    // Keep the accepted-head record until the replacement is confirmed. If
    // addLabels fails without writing, a targeted retry still needs that evidence
    // to distinguish a superseded review from outstanding author feedback.
    // Do not add a state if a human changed the PR after removal. Label APIs
    // have no compare-and-swap; preserve unrelated labels and recheck afterward.
    const latest = await readPr();
    if (!active(latest) || latest.head.sha !== pr.head.sha || statusOf(latest).length) return null;
    const beforeAddId = (await latestLabel(next, true))?.id || 0;
    let addError = null;
    try {
      await github.rest.issues.addLabels({ ...args, labels: [next] });
    } catch (error) {
      addError = error;
    }
    let confirmedUnwritten = false;
    try {
      const landed = await readPr();
      if (addError && !statusOf(landed).includes(next)) {
        confirmedUnwritten = true;
        if (state && active(landed) && !statusOf(landed).length) {
          (core.warning || core.info)(`PR #${number} lost its status label during handoff. `
            + `Run PR status label with pr_number=${number} to retry. `
            + 'Scheduled collection skips unlabeled PRs.');
        }
        throw addError;
      }
      if (!active(landed)) {
        const latestNext = addError ? await latestLabel(next, true) : null;
        if (!addError || (latestNext?.actor?.login === BOT && latestNext.id > beforeAddId)) {
          await remove(next);
        }
        return null;
      }
      if (landed.head.sha !== pr.head.sha
          || statusOf(landed).some(name => name !== next)) {
        const latestNext = await latestLabel(next, true);
        if ((!addError && !latestNext)
            || (latestNext?.actor?.login === BOT
              && (addError ? latestNext.id > beforeAddId : latestNext.id >= beforeAddId))) {
          await remove(next);
        }
        return null;
      }
      if (!statusOf(landed).includes(next)) return null;
      let applied = null;
      for (let attempt = 0; attempt < MAX_LABEL_EVENT_READS; attempt++) {
        const candidate = await latestLabel(next, true);
        if (candidate?.id > beforeAddId) {
          applied = candidate;
          break;
        }
      }
      if (!applied) {
        warnManualRecovery(addError
          ? 'failed with ambiguous addLabels outcome (write may have landed)'
          : 'could not confirm a new label event after bounded reads', next,
        { handoffId: 'unconfirmed', createdAt: new Date().toISOString() });
        if (addError) {
          if (typeof addError === 'object') addError._recheckWarned = true;
          throw addError;
        }
        return null;
      }
      if (applied.actor?.login !== BOT || !applied.id) return null;
      if (state === READY) await deleteMarkers(TRACKER);
      if (state === PROGRESS) await deleteMarkers(PROGRESS_RECORD);
      if (recoveredMarkerPattern) await deleteMarkers(recoveredMarkerPattern);
      core.info(`PR #${number}: ${state || 'none'} -> ${next}`);
      return { headSha: pr.head.sha, state: next, handoffId: applied.id,
        createdAt: applied.created_at || new Date(now).toISOString() };
    } catch (error) {
      if (!confirmedUnwritten && !error?._recheckWarned) {
        warnManualRecovery(addError
          ? 'failed with ambiguous addLabels outcome (write may have landed)'
          : 'failed after addLabels', next);
        if (error && typeof error === 'object') error._recheckWarned = true;
      }
      throw error;
    }
  };

  let boundary = handoff?.created_at || '';
  let superseded = false;
  let currentHeadBound = false;
  let needsMaintainer = false;
  let failedMergeBase = null;
  if (state === READY) {
    const records = await markerComments(TRACKER);
    const matching = records.find(comment => Number(TRACKER.exec(comment.body.trim())[2]) === handoff?.id);
    const authorized = Boolean(handoff?.actor?.login === BOT && matching)
      || await canDecide(handoff?.actor?.login);
    superseded = !!matching && TRACKER.exec(matching.body.trim())[1] !== pr.head.sha;
    // Fail closed immediately on explicit manual reconciliation, once the grace
    // window expires, or when the PR cannot pass signal-definition verification
    // (e.g. modified/deleted workflow). Unmodified PRs retain the 10-minute
    // grace window for an in-flight label swap; the 4-hour scheduled sweep
    // expires any unconfirmed label whose signal never landed.
    const pending = !matching && authorized
      && context.eventName !== 'workflow_dispatch'
      && now - Date.parse(boundary) < 10 * 60 * 1000
      && await verifySignalDefinition({
        github, owner, repo, pr,
        run: { head_sha: pr.head.sha, created_at: boundary },
        defaultBranch: event.repository?.default_branch,
      });
    currentHeadBound = (!!matching && !superseded) || pending;
    needsMaintainer = !authorized || (!matching && !pending);
    if (!superseded && !needsMaintainer) {
      const readiness = await checkMergeReadiness({
        github, owner, repo, number, headSha: pr.head.sha, baseName: pr.base.ref,
      });
      if (readiness.status === 'head-changed') return;
      // A base-only change invalidates the merge verdict, not independent
      // feedback on this same head. Continue reading reviews in that case.
      needsMaintainer = readiness.status === 'checked' && !readiness.passing;
      if (needsMaintainer) failedMergeBase = readiness.baseTip;
    }
  } else if (state === PROGRESS) {
    const matching = (await markerComments(PROGRESS_RECORD)).filter(comment =>
      Number(PROGRESS_RECORD.exec(comment.body.trim())[2]) === handoff?.id);
    superseded = matching.some(comment =>
      PROGRESS_RECORD.exec(comment.body.trim())[1] !== pr.head.sha);
    // Defer late non-current-head change requests while a newly applied
    // review-in-progress label awaits its trusted confirmation signal.
    const pendingProgress = !matching.length
      && Boolean(handoff?.actor?.login && handoff.actor.login !== BOT)
      && context.eventName !== 'workflow_dispatch'
      && now - Date.parse(boundary) < 10 * 60 * 1000
      && await verifySignalDefinition({
        github, owner, repo, pr,
        run: { head_sha: pr.head.sha, created_at: boundary },
        defaultBranch: event.repository?.default_branch,
      });
    currentHeadBound = (matching.length > 0 && !superseded) || pendingProgress;
  }
  // Classify existing reviews on the new head before applying a new queue
  // label; otherwise that label's timestamp would hide a completed review.
  if (superseded) boundary = '';

  // Every notification is only a wake-up. Durable API timestamps, bounded by
  // the current handoff, prevent replay without relying on scheduled scans.
  // Edits never change a review's submitted_at or a reply's created_at.
  preReadAt = new Date(now).toISOString();
  const allReviews = await github.paginate(github.rest.pulls.listReviews,
    { owner, repo, pull_number: number, per_page: 100 });
  const reviews = allReviews.filter(review =>
    review.user?.login && review.user.login !== pr.user?.login && review.submitted_at
    && REVIEW_STATES.includes(review.state))
    .sort((a, b) => a.submitted_at.localeCompare(b.submitted_at) || a.id - b.id);
  const activeCurrentReviews = reviews.filter(review =>
    review.commit_id === pr.head.sha && review.state !== 'DISMISSED');
  // Without a recorded handoff, do not reinterpret historical reviews over an
  // explicit state. Unlabeled PRs can still be classified from current facts.
  if (state && !handoff && !needsMaintainer) return;
  const timelineEvents = (state && handoff) || !state ? await timeline() : [];
  const handoffIndex = handoff
    ? timelineEvents.findIndex(item => item.event === 'labeled' && item.id === handoff.id)
    : -1;
  const afterBoundary = review => {
    if (review.submitted_at > boundary) return true;
    if (review.submitted_at !== boundary || handoffIndex < 0) return false;
    return timelineEvents.findIndex(item => item.event === 'reviewed' && item.id === review.id) > handoffIndex;
  };
  const fresh = activeCurrentReviews.filter(review =>
    afterBoundary(review) || _racingReviews?.has(review.id));
  const replayed = (state === AUTHOR && handoff) || !state
    ? replayHandoffHistory(timelineEvents, handoff || null)
    : { boundary: null, pendingBotSwap: false };
  const prevNonAuthor = replayed.boundary;
  const pendingBotSwap = !state && replayed.pendingBotSwap;
  // Old matrices may still include ordinary unlabeled PRs. Only a verified
  // interrupted bot swap needs unlabeled recovery from a scheduled sync.
  if (context.eventName === 'schedule' && !state && !pendingBotSwap) return;
  if (pendingBotSwap && [READY, PROGRESS].includes(replayed.source?.label?.name)) {
    const pattern = replayed.source.label.name === READY ? TRACKER : PROGRESS_RECORD;
    const prior = (await markerComments(pattern)).find(comment =>
      Number(pattern.exec(comment.body.trim())[2]) === replayed.source.id);
    if (prior && pattern.exec(prior.body.trim())[1] !== pr.head.sha) {
      superseded = true;
      boundary = '';
      recoveredMarkerPattern = pattern;
    }
  }
  const prevStateAt = prevNonAuthor?.created_at || '';
  const prevStateIndex = prevNonAuthor
    ? timelineEvents.findIndex(item => item.event === 'labeled' && item.id === prevNonAuthor.id)
    : -1;
  const afterPrevState = review => {
    if (!prevStateAt || review.submitted_at > prevStateAt) return true;
    if (review.submitted_at !== prevStateAt || prevStateIndex < 0) return false;
    return timelineEvents.findIndex(item => item.event === 'reviewed' && item.id === review.id) > prevStateIndex;
  };
  const afterExplicitBoundary = review => superseded || (state === AUTHOR || !state
    ? afterPrevState(review)
    : afterBoundary(review) || Boolean(_racingReviews?.has(review.id)));
  const needsCommitOrder = (() => {
    const seenCommits = new Map();
    for (const review of reviews) {
      if (!FORMAL_STATES.includes(review.state) || !review.commit_id) continue;
      const priorCommits = seenCommits.get(review.user.login);
      if (review.commit_id !== pr.head.sha && priorCommits
          && [...priorCommits].some(sha => sha !== review.commit_id)) {
        return true;
      }
      if (!priorCommits) seenCommits.set(review.user.login, new Set());
      seenCommits.get(review.user.login).add(review.commit_id);
    }
    return false;
  })();
  let parentsBySha = null;
  if (needsCommitOrder) {
    try {
      const commits = await github.paginate(github.rest.pulls.listCommits,
        { owner, repo, pull_number: number, per_page: 100 });
      parentsBySha = new Map(commits.map(commit => [
        commit.sha, (commit.parents || []).map(parent => parent.sha).filter(Boolean),
      ]));
    } catch (error) {
      if (error.status !== 404) throw error;
      parentsBySha = new Map();
    }
  }
  const opinions = latestFormalOpinions(reviews, pr.head.sha, parentsBySha);
  const oldHeadRequestsAllowed = !superseded && !currentHeadBound && Boolean(state || pendingBotSwap);
  const requests = [];
  for (const review of opinions.values()) {
    if (review.state !== 'CHANGES_REQUESTED') continue;
    // Preserve unanswered formal requests from the active handoff across a
    // push when review reconciliation is delayed, while keeping head-bound
    // records (current, pending readiness, or superseded) and fresh unlabeled
    // PRs scoped to the current head.
    if (!oldHeadRequestsAllowed && review.commit_id !== pr.head.sha) continue;
    if (!afterExplicitBoundary(review)) continue;
    if (await canDecide(review.user.login)) requests.push(review);
  }

  const readAuthorReplies = async reviewList => {
    const threadReplies = await github.paginate(github.rest.pulls.listReviewComments,
      { owner, repo, pull_number: number, per_page: 100 });
    const reviewIdsOf = buildThreadReviewLookup(threadReplies, pr.user?.login);
    // Review bodies authored by the PR author are responses, not independent
    // review completions. Empty self-annotations and standalone root notes
    // cannot advance the workflow.
    return [...await comments(),
      ...threadReplies.filter(reply => reply.in_reply_to_id)
        .map(reply => ({ ...reply, thread: true, ...reviewIdsOf(reply) })),
      ...reviewList.filter(review => review.state === 'COMMENTED').map(review =>
        ({ ...review, created_at: review.submitted_at }))].filter(reply =>
      reply.user?.login && reply.user.login === pr.user?.login && reply.body?.trim()
      && !reply.body.trim().startsWith('/') && reply.created_at);
  };
  const allAuthorReplies = (state === AUTHOR || requests.length)
    ? await readAuthorReplies(allReviews) : [];
  let unanswered = false;
  if (requests.length) {
    const trustedFormalReviews = [];
    for (const review of reviews) {
      if (!FORMAL_STATES.includes(review.state) || !afterExplicitBoundary(review)) continue;
      if (await canDecide(review.user.login)) trustedFormalReviews.push(review);
    }
    const dismissedAt = new Map();
    if (trustedFormalReviews.some(review => review.state === 'DISMISSED')) {
      for (const item of await timeline()) {
        if (item.event === 'review_dismissed'
            && item.dismissed_review?.state?.toUpperCase() === 'CHANGES_REQUESTED'
            && item.dismissed_review.review_id) {
          dismissedAt.set(item.dismissed_review.review_id, item.created_at);
        }
      }
    }
    unanswered = hasUnansweredRequest(requests, allAuthorReplies, trustedFormalReviews,
      pr.head.sha, dismissedAt, parentsBySha);
  }
  const automatedAuthorHandoff = state === AUTHOR && handoff?.actor?.login === BOT;
  const replyNeedsVerification = allAuthorReplies.some(reply => {
    if (reply.created_at > boundary || _racingReplies?.has(replyKey(reply))) return true;
    if (reply.created_at !== boundary || handoffIndex < 0) return false;
    const eventType = reply.submitted_at ? 'reviewed' : 'commented';
    return timelineEvents.findIndex(item => item.event === eventType && item.id === reply.id) > handoffIndex;
  });

  const priorOpinions = latestFormalOpinions(
    reviews.filter(review => !afterBoundary(review) && !_racingReviews?.has(review.id)),
    pr.head.sha, parentsBySha);
  let approvalWithdrawal = false;
  if (automatedAuthorHandoff) {
    const evolvingOpinions = new Map(priorOpinions);
    for (const review of reviews) {
      if (!FORMAL_STATES.includes(review.state)) continue;
      if (!afterBoundary(review) && !_racingReviews?.has(review.id)) continue;
      const login = review.user.login;
      const current = evolvingOpinions.get(login);
      if (!formalReviewSupersedes(current, review, pr.head.sha, parentsBySha)) continue;
      evolvingOpinions.set(login, review);
      if (review.state !== 'APPROVED') continue;
      const prior = priorOpinions.get(login);
      if (prior?.state !== 'CHANGES_REQUESTED') continue;
      // Separate checking whether this approval withdrew the pre-handoff
      // request from whether later requests remain unanswered (handled via
      // `unanswered`), so CR1 -> APPROVED -> CR2 -> DISMISSED(CR2) still clears
      // the automated author handoff while stale non-HEAD approvals do not.
      if (!formalReviewSupersedes(prior, review, pr.head.sha, parentsBySha)) continue;
      if (await canDecide(login)) approvalWithdrawal = true;
    }
  }
  let dismissalWithdrawal = false;
  for (const item of automatedAuthorHandoff ? await timeline() : []) {
    if (item.event !== 'review_dismissed'
        || (item.created_at <= boundary && !_racingDismissals?.has(dismissalKey(item)))
        || item.dismissed_review?.state?.toUpperCase() !== 'CHANGES_REQUESTED') continue;
    const dismissed = reviews.find(review => review.id === item.dismissed_review.review_id);
    // REST preserves the dismissed review's original submission time. An
    // unrelated approval dismissal cannot withdraw the active blocking request.
    if (dismissed && dismissed.submitted_at <= boundary
        && priorOpinions.get(dismissed.user.login)?.id === dismissed.id
        && await canDecide(dismissed.user.login)) {
      dismissalWithdrawal = true;
    }
  }

  const next = decideNextStatus({
    state, superseded, needsMaintainer, fresh, activeCurrentReviews,
    unanswered, replyNeedsVerification, approvalWithdrawal, dismissalWithdrawal,
  });
  const seenDismissals = next === AUTHOR && _depth < MAX_RECHECK_DEPTH
    ? new Set((await timeline()).filter(item => item.event === 'review_dismissed').map(dismissalKey))
    : null;
  // Only a merge-conditions decision depends on the base snapshot. Expired
  // confirmation, an old accepted head, and fresh review feedback stay valid
  // reasons for a handoff even if another PR advances the base in the meantime.
  const independentReview = fresh.some(review => ['COMMENTED', 'CHANGES_REQUESTED'].includes(review.state));
  const expectedBase = next === MAINTAINER && !independentReview ? failedMergeBase : null;
  const written = next ? await setStatus(next, expectedBase) : null;
  if (!written) return;
  if (_depth >= MAX_RECHECK_DEPTH) {
    warnManualRecovery('reached the bounded retry limit', next, written);
    return;
  }
  // Re-check for reviews, withdrawals or author replies that arrived after our
  // history read and before addLabels(), bound strictly to this written handoff.
  try {
    const seenReviews = new Set(allReviews.map(review => review.id));
    if (next === REVIEWABLE || next === MAINTAINER) {
      const latestReviews = await github.paginate(github.rest.pulls.listReviews,
        { owner, repo, pull_number: number, per_page: 100 });
      const racingReviews = new Set(latestReviews.filter(review => !seenReviews.has(review.id)
        && review.user?.login && review.user.login !== pr.user?.login
        && review.submitted_at
        && REVIEW_STATES.includes(review.state) && review.state !== 'DISMISSED'
        && (review.commit_id === pr.head.sha
          || (next === MAINTAINER && oldHeadRequestsAllowed
            && review.state === 'CHANGES_REQUESTED'))).map(r => r.id));
      if (racingReviews.size) {
        await sync({ github, context, core, number, now,
          _expected: written, _depth: _depth + 1, _racingReviews: racingReviews });
      }
    } else if (next === AUTHOR) {
      const seenReplies = new Set(allAuthorReplies.map(replyKey));
      const latestReviews = await github.paginate(github.rest.pulls.listReviews,
        { owner, repo, pull_number: number, per_page: 100 });
      const latestReplies = await readAuthorReplies(latestReviews);
      const racingReplies = new Set(latestReplies.map(replyKey).filter(key => !seenReplies.has(key)));
      const requestReviewers = new Set(requests.map(request => request.user?.login).filter(Boolean));
      const racingReviews = new Set(latestReviews.filter(review => !seenReviews.has(review.id)
        && review.state === 'APPROVED' && review.user?.login && review.user.login !== pr.user?.login
        && (review.commit_id === pr.head.sha || requestReviewers.has(review.user.login))
        && review.submitted_at).map(r => r.id));
      const racingDismissals = new Set((await timeline(true))
        .filter(item => item.event === 'review_dismissed'
          && item.dismissed_review?.state?.toUpperCase() === 'CHANGES_REQUESTED'
          && !seenDismissals.has(dismissalKey(item)))
        .map(dismissalKey));
      if (racingReplies.size || racingReviews.size || racingDismissals.size) {
        await sync({ github, context, core, number, now,
          _expected: written, _depth: _depth + 1,
          _racingReplies: racingReplies, _racingReviews: racingReviews, _racingDismissals: racingDismissals });
      }
    }
  } catch (error) {
    if (!error?._recheckWarned) {
      warnManualRecovery('failed', next, written);
      if (error && typeof error === 'object') error._recheckWarned = true;
    }
    throw error;
  }
}

module.exports = { collect, sync };
