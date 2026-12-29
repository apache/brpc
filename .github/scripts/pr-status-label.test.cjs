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

const { test } = require('node:test');
const assert = require('node:assert/strict');
const { collect, sync } = require('./pr-status-label.cjs');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const { createHash } = require('node:crypto');
const definition = readFileSync(join(__dirname, '../workflows/pr-label-signal.yml'));
const signalBlob = createHash('sha1').update(`blob ${definition.length}\0`).update(definition).digest('hex');

const HEAD = 'b'.repeat(40);
const OLD = 'a'.repeat(40);
const READY = 'status/ready-to-merge';
const REVIEWABLE = 'status/ready-for-review';
const MAINTAINER = 'status/awaiting-maintainer';
const AUTHOR = 'status/awaiting-author';
const PROGRESS = 'status/review-in-progress';
const BLOCKED = 'status/blocked';
const marker = (sha, id = 1) => `<!-- pr-status-label:ready-to-merge sha=${sha} label=${id} -->`;
const review = (state, overrides = {}) => ({ id: 10, state, commit_id: HEAD,
  user: { login: 'reviewer' }, submitted_at: '2026-11-28T02:00:00Z', ...overrides });

function fixture(options = {}) {
  const pr = { number: 1, state: options.state || 'open', draft: options.draft || false,
    head: { sha: HEAD }, base: options.base || { ref: 'master', sha: '0'.repeat(40) },
    user: Object.hasOwn(options, 'author') ? options.author : { login: 'author' },
    labels: (options.labels || []).map(name => ({ name })) };
  const comments = structuredClone(options.comments || []);
  const reviews = structuredClone(options.reviews || []);
  const timeline = options.timeline || (options.labels || [])
    .filter(name => name.startsWith('status/')).map((name, i) => ({
      id: i + 1, event: 'labeled', label: { name }, actor: { login: name === AUTHOR ? 'github-actions[bot]' : 'labeler' },
      created_at: name === AUTHOR ? '2026-11-28T02:30:00Z' : '2026-11-28T01:00:00Z',
    }));
  const writes = [];
  const warnings = [];
  let reads = 0;
  let reviewReads = 0;
  let checkPages = 0;
  let activeRecentQueries = 0;
  const checkShas = [];
  const labelRunName = `PR label #1 ${options.eventLabel || 'area/http'} sha=${options.eventHead || HEAD} at=${options.eventAt
    || options.timeline?.filter(item => item.event === 'labeled'
      && item.label?.name === options.eventLabel).at(-1)?.created_at || '2026-11-28T01:00:00Z'}`;
  const context = { repo: { owner: 'apache', repo: 'brpc' },
    eventName: options.eventName || 'workflow_run',
    payload: { action: options.action || 'opened', pull_request: {
      number: 1, head: { sha: options.eventHead || HEAD },
      updated_at: options.eventAt || options.timeline?.filter(item => item.event === 'labeled'
        && item.label?.name === options.eventLabel).at(-1)?.created_at || '2026-11-28T01:00:00Z' },
      inputs: options.eventName === 'workflow_dispatch' ? { pr_number: '1' } : undefined,
      label: { name: options.eventLabel },
      sender: { login: 'labeler' },
      repository: { id: 1, default_branch: 'master' }, workflow_run: {
        // GitHub sets workflow_run.name to the evaluated run-name when defined.
        name: labelRunName, event: 'pull_request',
        path: '.github/workflows/pr-label-signal.yml',
        head_sha: options.eventHead || HEAD,
        display_title: labelRunName,
        actor: options.payload && Object.hasOwn(options.payload, 'sender')
          ? options.payload.sender : { login: 'labeler' },
        created_at: options.action === 'labeled' ? options.eventAt
          || options.timeline?.filter(item => item.event === 'labeled'
            && item.label?.name === options.eventLabel).at(-1)?.created_at
          || '2026-11-28T01:00:00Z' : '2026-11-28T00:00:00Z',
        pull_requests: [{ number: 1, base: { repo: { full_name: 'apache/brpc' } } }],
      }, ...options.payload } };
  const issues = {
    listComments() {}, listEventsForTimeline() {},
    async removeLabel({ name }) {
      writes.push(['remove', name]);
      pr.labels = pr.labels.filter(label => label.name !== name);
      if (name.startsWith('status/')) {
        timeline.push({ id: timeline.length + 10, event: 'unlabeled', label: { name },
          actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T06:00:00Z' });
      }
    },
    async addLabels({ labels }) {
      writes.push(['add', ...labels]);
      if (options.failBeforeAdd) throw options.failBeforeAdd;
      for (const name of labels) {
        pr.labels.push({ name });
        if (name.startsWith('status/')) {
          timeline.push({ id: timeline.length + 10, event: 'labeled', label: { name },
            actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T06:00:00Z' });
        }
      }
      options.onAdd?.(pr, { reviews, comments, timeline });
    },
    async createComment({ body }) {
      writes.push(['comment', body]);
      comments.push({ id: comments.length + 100, user: { login: 'github-actions[bot]' }, body });
    },
    async updateComment({ comment_id, body }) {
      writes.push(['edit-comment', comment_id]);
      comments.find(comment => comment.id === comment_id).body = body;
    },
    async deleteComment({ comment_id }) {
      writes.push(['delete-comment', comment_id]);
      const index = comments.findIndex(comment => comment.id === comment_id);
      if (index >= 0) comments.splice(index, 1);
    },
  };
  const pulls = {
    async list() {
      return { data: options.openPrs || [] };
    },
    listCommits() {}, listReviews() {}, listReviewComments() {}, async get({ pull_number } = {}) {
      if (options.pullsByNumber && pull_number && Object.hasOwn(options.pullsByNumber, pull_number)) {
        return { data: structuredClone(options.pullsByNumber[pull_number]) };
      }
      options.onRead?.(pr, ++reads);
      return { data: structuredClone(pr) };
    },
  };
  const repos = { listPullRequestsAssociatedWithCommit() {}, getBranchRules() {},
    async listCommits() {
      if (options.baseWorkflowCommits) return { data: options.baseWorkflowCommits };
      return { data: [{ sha: 'e'.repeat(40) }] };
    },
    async compareCommitsWithBasehead() {
      if (options.compareError) throw Object.assign(new Error('Compare failed'), { status: options.compareError });
      return { data: { merge_base_commit: { sha: options.mergeBaseSha || '0'.repeat(40) } } };
    },
    async getContent({ ref }) {
      if (options.contentByRef && Object.hasOwn(options.contentByRef, ref)) {
        const entry = options.contentByRef[ref];
        if (entry === 404) throw Object.assign(new Error('Not found'), { status: 404 });
        return { data: { type: 'file', sha: entry } };
      }
      if (options.contentError && ref === (options.eventHead || HEAD)) {
        throw Object.assign(new Error('Content lookup failed'), { status: options.contentError });
      }
      return { data: { type: 'file',
        sha: options.tamperedSignal && ref === (options.eventHead || HEAD) ? 'modified' : signalBlob } };
    },
    async getCollaboratorPermissionLevel({ username }) {
      if (options.permissionError) throw Object.assign(new Error('Permission lookup failed'),
        { status: options.permissionError });
      return { data: { permission: options.permissionByUser?.[username] || options.permission || 'write' } };
    } };
  const search = options.searchItems ? {
    async issuesAndPullRequests() {
      return { data: { items: options.searchItems } };
    },
  } : undefined;
  const github = {
    rest: { pulls, issues, repos, ...(search ? { search } : {}) },
    async paginate(method, params = {}) {
      if (method === issues.listComments) return structuredClone(comments);
      if (method === issues.listEventsForTimeline) return timeline;
      if (method === pulls.listReviewComments) return options.threadReplies || [];
      if (method === pulls.listCommits) return options.commitsByPr?.[params.pull_number] || [];
      if (method === repos.getBranchRules) return options.rules || [];
      if (method === repos.listPullRequestsAssociatedWithCommit) {
        if (options.associatedPrError) {
          throw Object.assign(new Error('Commit lookup failed'), { status: options.associatedPrError });
        }
        return options.associatedPrs || [];
      }
      if (method === pulls.listReviews) {
        options.onListReviews?.(++reviewReads, reviews);
        return structuredClone(reviews);
      }
      if (method === pulls.list) {
        if (params.head) return options.pullsByHead?.[params.head] || [];
        return options.openPrs || [];
      }
      throw new Error('Unexpected API pagination');
    },
    async graphql(query, variables) {
      if (query.includes('states:[CLOSED, MERGED]')) {
        const closed = (options.closedPrs || []).filter(pr =>
          pr.labels?.some(label => variables.all.includes(label.name)))
          .slice(0, 5).map(pr => ({ number: pr.number }));
        return { repository: { pullRequests: { nodes: closed } } };
      }
      if (query.includes('states:OPEN, labels:$active')) {
        activeRecentQueries += 1;
        const recent = (options.openPrs || []).filter(pr => pr.state !== 'closed'
          && pr.labels?.some(label => variables.active.includes(label.name)))
          .sort((a, b) => (b.updatedAt || b.updated_at || '').localeCompare(a.updatedAt || a.updated_at || ''));
        const start = Number(variables.cursor || 0);
        return { repository: { pullRequests: {
          nodes: recent.slice(start, start + 100).map(pr => ({
            number: pr.number, isDraft: !!pr.draft, updatedAt: pr.updatedAt || pr.updated_at || null,
            timelineItems: { nodes: pr.lastLabel ? [pr.lastLabel] : [] },
          })),
          pageInfo: { hasNextPage: recent.length > start + 100, endCursor: String(start + 100) },
        } } };
      }
      if (query.includes('states:OPEN, labels:$all')) {
        const enrolled = (options.openPrs || []).filter(pr => pr.state !== 'closed'
          && pr.labels?.some(label => variables.all.includes(label.name)));
        const start = Number(variables.cursor || 0);
        return { repository: { pullRequests: {
          nodes: enrolled.slice(start, start + 100).map(pr => ({ number: pr.number, isDraft: !!pr.draft })),
          pageInfo: { hasNextPage: enrolled.length > start + 100, endCursor: String(start + 100) },
        } } };
      }
      if (query.includes('states:OPEN, labels:$ready')) {
        const ready = (options.openPrs || []).filter(pr => pr.state !== 'closed'
          && pr.labels?.some(label => variables.ready.includes(label.name)));
        const start = Number(variables.cursor || 0);
        return { repository: { pullRequests: {
          nodes: ready.slice(start, start + 100).map(pr => ({ number: pr.number, isDraft: !!pr.draft })),
          pageInfo: { hasNextPage: ready.length > start + 100, endCursor: String(start + 100) },
        } } };
      }
      if (!query.includes('object(oid:')) {
        return { repository: { pullRequest: {
          headRefOid: HEAD, baseRef: { name: pr.base.ref, target: { oid: options.baseTip?.() || pr.base.sha } },
          reviewDecision: null, mergeStateStatus: 'CLEAN', ...options.merge,
        } } };
      }
      checkShas.push(variables.sha);
      return { repository: { object: { statusCheckRollup: { contexts:
        options.checkPages?.[checkPages++] || {
          nodes: options.checksBySha?.[variables.sha] || options.checks || [],
          pageInfo: { hasNextPage: false },
        },
      } } } };
    },
  };
  return { pr, github, context, comments, reviews, timeline, writes, warnings, checkShas,
    get activeRecentQueries() { return activeRecentQueries; },
    async run() {
      await sync({ github, context, core: { info() {}, warning(msg) { warnings.push(msg); } },
        number: 1, now: options.now });
      return pr.labels.map(label => label.name).sort();
    } };
}

function signalOptions(reviews, extra = {}) {
  return { labels: [PROGRESS], reviews, eventName: 'workflow_run',
    payload: { workflow_run: { name: 'PR activity signal',
      event: 'pull_request', head_sha: HEAD,
      pull_requests: [{ number: 1, head: { sha: HEAD }, base: { repo: { full_name: 'apache/brpc' } } }],
      display_title: `PR review signal #1 review #${reviews[reviews.length - 1].id}` } }, ...extra };
}

test('new PR gets its initial state without replacing unrelated labels', async () => {
  assert.deepEqual(await fixture({ labels: ['area/http'] }).run(), ['area/http', REVIEWABLE]);
});

test('draft and closed PRs clear statuses and trusted readiness records', async () => {
  for (const lifecycle of [{ draft: true }, { state: 'closed' }]) {
    const f = fixture({ ...lifecycle, action: 'labeled', eventLabel: READY,
      labels: [READY, 'area/http'], comments: [
        { id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) },
      ] });
    assert.deepEqual(await f.run(), ['area/http']);
    assert.equal(f.comments.length, 0);
  }
});

test('draft cleanup stops if the PR becomes active', async () => {
  const f = fixture({ draft: true, labels: [REVIEWABLE], onRead(pr, count) {
    if (count === 2) { pr.draft = false; pr.labels = [{ name: PROGRESS }]; }
  } });
  assert.deepEqual(await f.run(), [PROGRESS]);
  assert.equal(f.writes.length, 0);
});

test('reopening an unlabeled PR restores ready-for-review', async () => {
  assert.deepEqual(await fixture({ action: 'reopened' }).run(), [REVIEWABLE]);
});

test('queued initial event does not overwrite a review already in progress', async () => {
  assert.deepEqual(await fixture({ labels: [PROGRESS] }).run(), [PROGRESS]);
});

test('current-head readiness is recorded only after a single valid label', async () => {
  const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.comments[0].body, marker(HEAD));
});

test('readiness requires a labeler with write, maintain or admin permission', async () => {
  for (const permission of ['write', 'maintain', 'admin', 'triage', 'read', 'none']) {
    const allowed = ['write', 'maintain', 'admin'].includes(permission);
    const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY, permission });
    assert.deepEqual(await f.run(), [allowed ? READY : MAINTAINER]);
    assert.equal(f.comments.length, allowed ? 1 : 0);
  }
  const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    payload: { sender: undefined } });
  assert.deepEqual(await f.run(), [MAINTAINER]);
  assert.equal(f.comments.length, 0);
});

test('new head invalidates readiness without using commit timestamps', async () => {
  const f = fixture({ labels: [READY], action: 'synchronize', comments: [
    { id: 1, user: { login: 'github-actions[bot]' }, body: marker(OLD) },
  ] });
  assert.deepEqual(await f.run(), [REVIEWABLE]);
  assert.equal(f.comments.length, 0);
});

test('stale push event does not invalidate a newer handoff', async () => {
  const f = fixture({ labels: [READY], action: 'synchronize', eventHead: OLD,
    comments: [botRecord(marker(HEAD))] });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.writes.length, 0);
});

test('current-head tracker survives a delayed push and optional CI failure', async () => {
  const f = fixture({ labels: [READY], action: 'synchronize',
    merge: { mergeStateStatus: 'UNSTABLE' }, comments: [
      { id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) },
    ] });
  assert.deepEqual(await f.run(), [READY]);
});

test('forged or quoted trackers cannot preserve readiness or be edited/deleted', async () => {
  for (const comment of [
    { id: 1, user: { login: 'author' }, body: marker(HEAD) },
    { id: 2, user: { login: 'github-actions[bot]' }, body: `Quoted example: ${marker(HEAD)}` },
  ]) {
    const f = fixture({ labels: [READY], action: 'synchronize', comments: [comment] });
    assert.deepEqual(await f.run(), [MAINTAINER]);
    assert.deepEqual(f.comments, [comment]);
  }
});

test('stale unlabeled event does not remove the record of a reapplied label', async () => {
  const f = fixture({ labels: [READY], action: 'unlabeled', eventLabel: READY,
    comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.comments.length, 1);
});

test('required merge constraints return readiness to maintainer', async () => {
  const f = fixture({ labels: [READY], merge: { reviewDecision: 'REVIEW_REQUIRED' },
    comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('applying ready-to-merge immediately checks the required merge conditions', async () => {
  const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    merge: { reviewDecision: 'REVIEW_REQUIRED' } });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('required check failure or pending status invalidates readiness, optional failure does not', async () => {
  for (const [check, expected] of [
    [{ isRequired: true, status: 'COMPLETED', conclusion: 'FAILURE' }, MAINTAINER],
    [{ isRequired: true, state: 'PENDING' }, MAINTAINER],
    [{ isRequired: false, status: 'COMPLETED', conclusion: 'FAILURE' }, READY],
    [{ isRequired: true, status: 'COMPLETED', conclusion: 'SKIPPED' }, READY],
  ]) {
    const f = fixture({ labels: [READY], checks: [check], comments: [
      { id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) },
    ] });
    assert.deepEqual(await f.run(), [expected]);
  }
});

test('required checks are read beyond the first page', async () => {
  const f = fixture({ labels: [READY], checkPages: [
    { nodes: [], pageInfo: { hasNextPage: true, endCursor: 'page2' } },
    { nodes: [{ isRequired: true, state: 'FAILURE' }], pageInfo: { hasNextPage: false } },
  ], comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('concurrent head or handoff change aborts the old decision', async () => {
  for (const change of [pr => { pr.head.sha = OLD; },
    pr => { pr.labels = [{ name: BLOCKED }]; }]) {
    const f = fixture({ onRead(pr, count) { if (count === 2) change(pr); } });
    await f.run();
    assert.equal(f.writes.length, 0);
  }
});

test('a handoff inserted between removal and addition is preserved', async () => {
  const f = fixture(signalOptions([review('COMMENTED')], { onRead(pr, count) {
    if (count === 3) pr.labels = [{ name: BLOCKED }];
  } }));
  assert.deepEqual(await f.run(), [BLOCKED]);
  assert.ok(!f.writes.some(write => write[0] === 'add'));
});

test('current-head COMMENT review completes handoff without implying approval', async () => {
  assert.deepEqual(await fixture(signalOptions([review('COMMENTED')])).run(), [MAINTAINER]);
});

test('approval also needs maintainer decision before ready-to-merge', async () => {
  assert.deepEqual(await fixture(signalOptions([review('APPROVED')])).run(), [MAINTAINER]);
});

test('trusted changes request routes to author; outside reviewer routes to maintainer', async () => {
  assert.deepEqual(await fixture(signalOptions([review('CHANGES_REQUESTED')])).run(), [AUTHOR]);
  assert.deepEqual(await fixture(signalOptions([review('CHANGES_REQUESTED')],
    { permission: 'read' })).run(), [MAINTAINER]);
});

test('new blocking feedback invalidates readiness even without a required-review rule', async () => {
  const f = fixture(signalOptions([review('CHANGES_REQUESTED')], { labels: [READY],
    comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] }));
  assert.deepEqual(await f.run(), [AUTHOR]);
});

test('an optional positive review does not undo maintainer merge readiness', async () => {
  const f = fixture(signalOptions([review('APPROVED')], { labels: [READY],
    comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] }));
  assert.deepEqual(await f.run(), [READY]);
});

test('new ambiguous or outside feedback revokes readiness for maintainer evaluation', async () => {
  for (const state of ['COMMENTED', 'CHANGES_REQUESTED']) {
    const f = fixture(signalOptions([review(state)], { labels: [READY], permission: 'none',
      comments: [{ id: 1, user: { login: 'github-actions[bot]' }, body: marker(HEAD) }] }));
    assert.deepEqual(await f.run(), [MAINTAINER]);
    assert.equal(f.comments.length, 0);
  }
});

test('missing collaborators are untrusted while other permission errors propagate', async () => {
  for (const permissionError of [404, 403, 500]) {
    for (const f of [
      fixture(signalOptions([review('CHANGES_REQUESTED')], { permissionError })),
      fixture({ labels: [READY], action: 'labeled', eventLabel: READY, permissionError }),
    ]) {
      if (permissionError === 404) {
        assert.deepEqual(await f.run(), [MAINTAINER]);
      } else {
        await assert.rejects(f.run(), error => error.status === permissionError);
        assert.equal(f.writes.length, 0);
      }
    }
  }
});

test('another reviewer approval does not clear a blocking request', async () => {
  const reviews = [review('CHANGES_REQUESTED'), review('APPROVED',
    { id: 11, user: { login: 'other-reviewer' } })];
  assert.deepEqual(await fixture(signalOptions(reviews)).run(), [AUTHOR]);
});

test('reviewer followup supersedes their own previous changes request', async () => {
  const reviews = [review('CHANGES_REQUESTED'), review('APPROVED', { id: 11 })];
  assert.deepEqual(await fixture(signalOptions(reviews)).run(), [MAINTAINER]);
});

test('reviewer COMMENT does not withdraw their existing formal changes request', async () => {
  const reviews = [review('CHANGES_REQUESTED'), review('COMMENTED', { id: 11 })];
  assert.deepEqual(await fixture(signalOptions(reviews)).run(), [AUTHOR]);
});

test('withdrawal of the active blocking review returns to maintainer', async () => {
  const reviews = [review('CHANGES_REQUESTED'), review('APPROVED',
    { id: 11, submitted_at: '2026-11-28T03:00:00Z' })];
  const f = fixture(signalOptions(reviews, { labels: [AUTHOR] }));
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('dismissal uses GitHub history rather than relay creation time', async () => {
  const f = fixture(signalOptions([review('DISMISSED')], { labels: [AUTHOR], timeline: [
    { id: 1, event: 'labeled', label: { name: AUTHOR }, actor: { login: 'github-actions[bot]' },
      created_at: '2026-11-28T03:00:00Z' },
    { event: 'review_dismissed', created_at: '2026-11-28T04:00:00Z',
      dismissed_review: { review_id: 10, state: 'changes_requested' } },
  ] }));
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('author reply asks maintainer to verify; other comments do not change handoff', async () => {
  for (const [login, expected] of [['author', MAINTAINER], ['other', AUTHOR]]) {
    const f = fixture({ labels: [AUTHOR], eventName: 'issue_comment',
      payload: { comment: { user: { login }, body: 'Here is the clarification.',
        created_at: '2026-11-28T04:00:00Z' }
      }, comments: [{ user: { login }, body: 'Here is the clarification.',
        created_at: '2026-11-28T04:00:00Z' }] });
    assert.deepEqual(await f.run(), [expected]);
  }
});

test('a push alone does not answer author feedback', async () => {
  assert.deepEqual(await fixture({ action: 'synchronize', labels: [AUTHOR] }).run(), [AUTHOR]);
});

test('author response to a formal request remains a maintainer verification task', async () => {
  const f = fixture(signalOptions([review('CHANGES_REQUESTED')], { comments: [
    { id: 1, user: { login: 'author' }, body: 'Please verify the clarification.',
      created_at: '2026-11-28T03:00:00Z' },
  ] }));
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('old-head and nonexistent review signals do not update labels', async () => {
  for (const reviews of [[review('COMMENTED', { commit_id: OLD })], []]) {
    const f = fixture(signalOptions([review('COMMENTED')], { reviews }));
    assert.deepEqual(await f.run(), [PROGRESS]);
    assert.equal(f.writes.length, 0);
  }
});

test('an old review completion does not replay over a newer accepted task', async () => {
  const f = fixture(signalOptions([review('COMMENTED')], { timeline: [
    { event: 'labeled', label: { name: PROGRESS }, created_at: '2026-11-28T03:00:00Z' },
  ] }));
  assert.deepEqual(await f.run(), [PROGRESS]);
});

test('targeted reconciliation preserves an explicit handoff even when old reviews exist', async () => {
  const f = fixture({ labels: [PROGRESS], reviews: [review('COMMENTED')], eventName: 'workflow_dispatch',
    timeline: [{ id: 1, event: 'labeled', label: { name: PROGRESS },
      created_at: '2026-11-28T03:00:00Z' }] });
  assert.deepEqual(await f.run(), [PROGRESS]);
  assert.equal(f.writes.length, 0);
});

test('reconciliation repairs a missing state from current reviews and preserves blockers', async () => {
  assert.deepEqual(await fixture({ eventName: 'workflow_dispatch', reviews: [review('COMMENTED')] }).run(),
    [MAINTAINER]);
  assert.deepEqual(await fixture(signalOptions([review('APPROVED')], { labels: [BLOCKED] })).run(),
    [BLOCKED]);
});

test('conflicting statuses are reported once, with no arbitrary selection', async () => {
  const f = fixture({ labels: [AUTHOR, MAINTAINER] });
  assert.deepEqual(await f.run(), [AUTHOR, MAINTAINER].sort());
  await f.run();
  assert.equal(f.comments.length, 1);
});

test('collection ignores issues and accepts PR comments without slash commands', async () => {
  for (const [pull_request, expected] of [[undefined, []], [{ url: 'pr' }, [1]]]) {
    const f = fixture({ eventName: 'issue_comment', payload: {
      issue: { number: 1, pull_request }, pull_request: undefined } });
    assert.deepEqual(await collect(f), expected);
  }
});

test('relay collection ignores titles and uses only GitHub PR associations', async () => {
  const f = fixture({ eventName: 'workflow_run', payload: { pull_request: undefined,
    workflow_run: { name: 'PR activity signal', event: 'pull_request', head_sha: HEAD,
      display_title: 'PR review signal #999 review #10',
      pull_requests: [{ number: 1, base: { repo: { full_name: 'apache/brpc' } } }] } } });
  assert.deepEqual(await collect(f), [1]);
  for (const rejected of ['push', 'pull_request_review', 'pull_request_review_comment']) {
    f.context.payload.workflow_run.event = rejected;
    assert.deepEqual(await collect(f), []);
  }
  f.context.payload.workflow_run.event = 'pull_request';
  f.context.payload.workflow_run.pull_requests = [];
  assert.deepEqual(await collect(f), []); // A forged title cannot fill a missing association.
  const fallback = fixture({ eventName: 'workflow_run', associatedPrs: [
    { number: 2, base: { repo: { full_name: 'apache/brpc' } } },
    { number: 3, base: { repo: { full_name: 'other/brpc' } } },
  ], payload: { pull_request: undefined, workflow_run: {
    name: 'PR activity signal', event: 'pull_request', head_sha: HEAD } } });
  assert.deepEqual(await collect(fallback), [2]);
  f.context.payload.repository.id = 123;
  f.context.payload.workflow_run.pull_requests = [
    { number: 4, base: { repo: { id: 123 } } },
    { number: 5, base: { repo: { id: 456 } } },
    { number: 6 },
  ];
  assert.deepEqual(await collect(f), [4]);
});

test('scheduled sweep collects only ready-to-merge and stale closed PRs with a bounded cap and rotation', async () => {
  const readyPr = number => ({ number, labels: [{ name: READY }] });
  const empty = fixture({ eventName: 'schedule', openPrs: [
    { number: 1, labels: [{ name: AUTHOR }] },
    { number: 2, labels: [{ name: REVIEWABLE }] },
  ], closedPrs: [{ number: 3, labels: [{ name: 'area/http' }] }] });
  assert.deepEqual(await collect(empty), []);

  const bounded = fixture({ eventName: 'schedule',
    openPrs: [
      ...Array.from({ length: 12 }, (_, i) => readyPr(i + 1)),
      { number: 99, labels: [{ name: MAINTAINER }] },
    ],
    closedPrs: [
      { number: 201, labels: [{ name: AUTHOR }] },
      { number: 202, labels: [{ name: READY }] },
    ] });
  const slot0 = await collect({ ...bounded, now: 0 });
  const slot1 = await collect({ ...bounded, now: 4 * 3600 * 1000 });
  assert.equal(slot0.length, 10);
  assert.equal(slot1.length, 10);
  assert.deepEqual(slot0.slice(0, 2), [201, 202]);
  assert.deepEqual(slot0.slice(2), [1, 2, 3, 4, 5, 6, 7, 8]);
  assert.deepEqual(slot1.slice(2), [6, 7, 8, 9, 10, 11, 12, 1]);

  // Paginates beyond 100 READY PRs before rotating so older READY PRs are never starved.
  const large = fixture({ eventName: 'schedule',
    openPrs: Array.from({ length: 101 }, (_, i) => readyPr(i + 1)) });
  const visited = new Set();
  for (let slot = 0; slot < 21; slot++) {
    const batch = await collect({ ...large, now: slot * 4 * 3600 * 1000 });
    assert.equal(batch.length, 10);
    for (const num of batch) visited.add(num);
  }
  assert.equal(visited.size, 101);
  assert.ok(visited.has(101));
});

test('ready rotation covers every PR when cleanup volume changes or fills its quota', async () => {
  for (const [count, closedPattern] of [[15, [5, 0, 5]], [20, [5]]]) {
    const visited = new Set();
    for (let slot = 0; slot < Math.ceil(count / 5); slot++) {
      const f = fixture({ eventName: 'schedule',
        openPrs: Array.from({ length: count }, (_, i) => ({ number: i + 1, labels: [{ name: READY }] })),
        closedPrs: Array.from({ length: closedPattern[slot % closedPattern.length] }, (_, i) => ({
          number: 201 + i, labels: [{ name: AUTHOR }],
        })),
      });
      const batch = await collect({ ...f, now: slot * 4 * 3600 * 1000 });
      assert.ok(batch.length <= 10);
      for (const number of batch) if (number <= count) visited.add(number);
    }
    assert.equal(visited.size, count);
  }
});

test('drafts and closed PRs share the cleanup quota without starving ready PRs', async () => {
  const f = fixture({ eventName: 'schedule',
    openPrs: [
      ...Array.from({ length: 100 }, (_, i) => ({ number: 300 + i, labels: [{ name: AUTHOR }] })),
      ...[REVIEWABLE, PROGRESS, AUTHOR, MAINTAINER, READY, BLOCKED].map((name, i) => ({
        number: 200 + i, draft: true, labels: [{ name }],
      })),
      ...Array.from({ length: 15 }, (_, i) => ({ number: i + 1, labels: [{ name: READY }] })),
    ],
    closedPrs: Array.from({ length: 5 }, (_, i) => ({ number: 500 + i, labels: [{ name: AUTHOR }] })),
  });
  const visited = new Set();
  for (let slot = 0; slot < 3; slot++) {
    const batch = await collect({ ...f, now: slot * 4 * 3600 * 1000 });
    assert.equal(batch.length, 10);
    assert.equal(batch.filter(n => n >= 200).length, 5);
    assert.ok(!batch.some(n => n >= 300 && n < 400));
    for (const number of batch) visited.add(number);
  }
  for (const number of [...Array.from({ length: 15 }, (_, i) => i + 1),
    ...Array.from({ length: 6 }, (_, i) => 200 + i), ...Array.from({ length: 5 }, (_, i) => 500 + i)]) {
    assert.ok(visited.has(number));
  }
});

test('scheduled sweep revokes dirty or expired readiness, cleans closed PRs, skips legacy non-ready PRs, and keeps post-write recheck', async () => {
  for (const [mergeStateStatus, expected] of [['DIRTY', MAINTAINER], ['CLEAN', READY]]) {
    const f = fixture({ eventName: 'schedule',
      labels: [READY], comments: [botRecord(marker(HEAD))], merge: { mergeStateStatus } });
    assert.deepEqual(await f.run(), [expected]);
  }
  // Expired unconfirmed readiness (including after a prior multi-status conflict) is revoked on sweep.
  const expiredUnconfirmed = fixture({ eventName: 'schedule',
    labels: [READY], now: Date.parse('2026-11-28T06:00:00Z'),
    timeline: [labelEvent(READY, '04:00')] });
  assert.deepEqual(await expiredUnconfirmed.run(), [MAINTAINER]);

  // Closed PR carrying a stale workflow label is cleaned up on sweep.
  const staleClosed = fixture({ eventName: 'schedule', state: 'closed',
    labels: [AUTHOR, 'area/http'] });
  assert.deepEqual(await staleClosed.run(), ['area/http']);

  // Legacy queued scheduled jobs for active non-ready PRs are skipped without reads/writes.
  const legacyNonReady = fixture({ eventName: 'schedule',
    labels: [PROGRESS], reviews: [review('COMMENTED')] });
  assert.deepEqual(await legacyNonReady.run(), [PROGRESS]);
  assert.equal(legacyNonReady.writes.length, 0);

  // Post-write recheck after a scheduled sweep moves READY -> MAINTAINER must still run.
  const racingRequest = fixture({ eventName: 'schedule',
    labels: [READY], comments: [botRecord(marker(HEAD))], merge: { mergeStateStatus: 'DIRTY' },
    onAdd(_pr, { reviews }) {
      if (!reviews.length) {
        reviews.push(review('CHANGES_REQUESTED', { id: 22, user: { login: 'other' },
          submitted_at: '2026-11-28T05:59:59Z' }));
      }
    } });
  assert.deepEqual(await racingRequest.run(), [AUTHOR]);

  // Both PR snapshots retain the old SHA as the target branch advances.
  let tip = 'b'.repeat(40);
  const baseMovedBeforeWrite = fixture({ eventName: 'schedule',
    labels: [READY], comments: [botRecord(marker(HEAD))], merge: { mergeStateStatus: 'DIRTY' },
    baseTip: () => tip, onRead(pr, count) { if (count === 2) tip = 'c'.repeat(40); } });
  assert.deepEqual(await baseMovedBeforeWrite.run(), [READY]);
  assert.equal(baseMovedBeforeWrite.writes.length, 0);

  // A stable live tip is sufficient even if the PR baseline is old.
  const stable = fixture({ eventName: 'schedule', labels: [READY],
    comments: [botRecord(marker(HEAD))], baseTip: () => tip, merge: { mergeStateStatus: 'DIRTY' } });
  assert.deepEqual(await stable.run(), [MAINTAINER]);

  // Concurrent base-branch updates must not abort unrelated non-READY transitions.
  const nonReadyBaseMove = fixture({ eventName: 'issue_comment', labels: [AUTHOR],
    reviews: [review('CHANGES_REQUESTED')],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Fixed.', created_at: '2026-11-28T03:00:00Z' }],
    onRead(pr, count) {
      if (count === 2) pr.base.sha = 'c'.repeat(40);
    } });
  assert.deepEqual(await nonReadyBaseMove.run(), [MAINTAINER]);
});

test('targeted dispatch recovers a failed swap missed by fresh scheduled collection', async () => {
  const failedScheduledSwap = fixture({ eventName: 'schedule',
    openPrs: [{ number: 1, labels: [{ name: READY }] }],
    labels: [READY], comments: [botRecord(marker(HEAD))],
    reviews: [review('APPROVED')],
    merge: { mergeStateStatus: 'DIRTY' },
    failBeforeAdd: Object.assign(new Error('Bad gateway'), { status: 502 }) });
  assert.deepEqual(await collect(failedScheduledSwap), [1]);
  await assert.rejects(failedScheduledSwap.run(), /Bad gateway/);
  assert.deepEqual(failedScheduledSwap.pr.labels, []);

  const retry = {
    labels: [], comments: failedScheduledSwap.comments,
    timeline: failedScheduledSwap.timeline, reviews: failedScheduledSwap.reviews,
    merge: { mergeStateStatus: 'DIRTY' },
  };
  const sweep = fixture({ ...retry, eventName: 'schedule', openPrs: [failedScheduledSwap.pr] });
  assert.deepEqual(await collect(sweep), []);
  const manual = fixture({ ...structuredClone(retry), eventName: 'workflow_dispatch' });
  assert.deepEqual(await collect(manual), [1]);
  assert.deepEqual(await manual.run(), [MAINTAINER]);
  // Rerunning just the failed job can reuse the original matrix entry.
  assert.deepEqual(await sweep.run(), [MAINTAINER]);
});

test('legacy scheduled jobs do not enroll unrelated unlabeled PRs', async () => {
  for (const reviews of [[], [review('COMMENTED')]]) {
    const f = fixture({ eventName: 'schedule', labels: [], reviews,
      payload: { schedule: '17,47 * * * *' } });
    assert.deepEqual(await f.run(), []);
    assert.equal(f.writes.length, 0);
  }
  const manuallyUnlabeled = fixture({ eventName: 'schedule', labels: [], timeline: [
    { id: 1, event: 'labeled', label: { name: PROGRESS }, actor: { login: 'maintainer' },
      created_at: '2026-11-28T01:00:00Z' },
    { id: 2, event: 'unlabeled', label: { name: PROGRESS }, actor: { login: 'maintainer' },
      created_at: '2026-11-28T02:00:00Z' },
  ] });
  assert.deepEqual(await manuallyUnlabeled.run(), []);
  assert.equal(manuallyUnlabeled.writes.length, 0);
});

test('base changes during merge checks do not hide fresh reviews on the same head', async () => {
  for (const [state, expected] of [['COMMENTED', MAINTAINER], ['CHANGES_REQUESTED', AUTHOR], ['APPROVED', READY]]) {
    const f = fixture({ eventName: 'schedule', labels: [READY],
      comments: [botRecord(marker(HEAD))], reviews: [review(state)],
      merge: { baseRef: { name: 'release', target: { oid: 'd'.repeat(40) } }, mergeStateStatus: 'DIRTY' },
      onRead(pr, count) { if (count === 2) pr.base.ref = 'release'; } });
    assert.deepEqual(await f.run(), [expected]);
  }
  const changedHead = fixture({ eventName: 'schedule', labels: [READY],
    comments: [botRecord(marker(HEAD))], reviews: [review('CHANGES_REQUESTED')],
    merge: { headRefOid: OLD, baseRef: { name: 'release', target: { oid: 'd'.repeat(40) } }, mergeStateStatus: 'DIRTY' } });
  assert.deepEqual(await changedHead.run(), [READY]);
  assert.equal(changedHead.writes.length, 0);
});

test('base advances do not retain readiness invalidated independently of merge conditions', async () => {
  const advanceBase = (pr, count) => { if (count === 2) pr.base.sha = 'c'.repeat(40); };
  const oldHead = fixture({ eventName: 'schedule', labels: [READY],
    comments: [botRecord(marker(OLD))], onRead: advanceBase });
  assert.deepEqual(await oldHead.run(), [REVIEWABLE]);

  const expired = fixture({ eventName: 'schedule', labels: [READY],
    now: Date.parse('2026-11-28T01:11:00Z'), onRead: advanceBase });
  assert.deepEqual(await expired.run(), [MAINTAINER]);

  for (const [state, expected] of [['CHANGES_REQUESTED', AUTHOR], ['COMMENTED', MAINTAINER]]) {
    const feedback = fixture({ eventName: 'schedule', labels: [READY],
      comments: [botRecord(marker(HEAD))], reviews: [review(state)],
      merge: { mergeStateStatus: 'DIRTY' }, onRead: advanceBase });
    assert.deepEqual(await feedback.run(), [expected]);
  }
});

test('manual dispatch accepts only an explicit valid PR number', async () => {
  const f = fixture({ eventName: 'workflow_dispatch', payload: {
    pull_request: undefined, inputs: { pr_number: '12' } } });
  assert.deepEqual(await collect(f), [12]);
  for (const invalid of ['-1', 'abc', '1.5']) {
    f.context.payload.inputs.pr_number = invalid;
    await assert.rejects(collect(f), /positive integer/);
  }
});

test('untargeted dispatches and unknown events never read historical PRs', async () => {
  for (const eventName of ['workflow_dispatch', 'unknown']) {
    const f = fixture({ eventName, payload: { pull_request: undefined, inputs: undefined } });
    f.github.paginate = async () => { throw new Error('Historical API read'); };
    f.github.graphql = async () => { throw new Error('Historical API query'); };
    assert.deepEqual(await collect(f), []);
  }
});

test('already queued untargeted dispatch matrix jobs leave PR labels untouched', async () => {
  for (const inputs of [undefined, { pr_number: '2' }]) {
    const f = fixture({ eventName: 'workflow_dispatch', labels: [READY], payload: { inputs } });
    assert.deepEqual(await f.run(), [READY]);
    assert.equal(f.writes.length, 0);
  }
});

const labelEvent = (name, at, extra = {}) => ({ id: 1, event: 'labeled', label: { name },
  actor: { login: 'labeler' }, created_at: `2026-11-28T${at}:00Z`, ...extra });
const botRecord = body => ({ id: 99, user: { login: 'github-actions[bot]' }, body });
const progressMarker = (sha, id = 1) =>
  `<!-- pr-status-label:review-in-progress sha=${sha} label=${id} -->`;

test('a new relay cannot replay an edited review over a later handoff', async () => {
  for (const state of [PROGRESS, READY]) {
    const f = fixture(signalOptions([review('COMMENTED')], { labels: [state],
      timeline: [labelEvent(state, '03:00')],
      comments: state === READY ? [botRecord(marker(HEAD))] : [],
      payload: { workflow_run: { name: 'PR activity signal',
        display_title: 'PR review signal #1 review #10', created_at: '2026-11-28T05:00:00Z' } },
    }));
    assert.deepEqual(await f.run(), [state]);
    assert.equal(f.writes.length, 0);
  }
});

test('author self-review cannot complete an independent review but can answer feedback', async () => {
  const selfReview = review('COMMENTED', { user: { login: 'author' }, body: 'Please verify.',
    submitted_at: '2026-11-28T04:00:00Z' });
  for (const state of [REVIEWABLE, PROGRESS, AUTHOR]) {
    const f = fixture(signalOptions([selfReview], { labels: [state] }));
    assert.deepEqual(await f.run(), [state === AUTHOR ? MAINTAINER : state]);
  }
});

test('queued or edited old author replies do not answer a newer handoff', async () => {
  const reply = { user: { login: 'author' }, body: 'Old clarification.',
    created_at: '2026-11-28T01:00:00Z', updated_at: '2026-11-28T04:00:00Z' };
  for (const eventName of ['issue_comment', 'workflow_dispatch']) {
    const f = fixture({ eventName, labels: [AUTHOR], comments: [reply],
      payload: { comment: reply }, reviews: [review('CHANGES_REQUESTED'),
        review('APPROVED', { id: 11, user: { login: 'other' },
          submitted_at: '2026-11-28T05:00:00Z' })] });
    assert.deepEqual(await f.run(), [AUTHOR]);
  }
});

test('a fresh review-thread reply asks for verification and an old one does not', async () => {
  for (const [at, expected] of [['01:00', AUTHOR], ['04:00', MAINTAINER]]) {
    const f = fixture({ eventName: 'workflow_dispatch', labels: [AUTHOR],
      reviews: [review('CHANGES_REQUESTED')], threadReplies: [
        { id: 123, user: { login: 'reviewer' }, pull_request_review_id: 10, body: 'Change this.' },
        { user: { login: 'author' }, body: 'Addressed here.', in_reply_to_id: 123,
          created_at: `2026-11-28T${at}:00Z` },
      ] });
    assert.deepEqual(await f.run(), [expected]);
  }
});

test('targeted reconciliation recovers a missed completion without resetting a newer review', async () => {
  const f = fixture({ eventName: 'workflow_dispatch', labels: [PROGRESS], reviews: [review('COMMENTED')] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
  const newer = fixture({ eventName: 'workflow_dispatch', labels: [PROGRESS],
    reviews: [review('COMMENTED')], timeline: [labelEvent(PROGRESS, '03:00')] });
  assert.deepEqual(await newer.run(), [PROGRESS]);
});

test('readiness records survive either order of a maintainer label swap', async () => {
  const f = fixture({ labels: [READY], action: 'unlabeled', eventLabel: MAINTAINER,
    now: Date.parse('2026-11-28T04:01:00Z'), timeline: [labelEvent(READY, '04:00')] });
  f.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.writes.length, 0); // The exact-head recording job is still pending.
  f.context.payload.action = 'labeled';
  f.context.payload.label.name = READY;
  f.context.payload.workflow_run.path = '.github/workflows/pr-label-signal.yml';
  f.context.payload.workflow_run.display_title = `PR label #1 ${READY} sha=${HEAD} at=2026-11-28T04:00:00Z`;
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.comments[0].body, marker(HEAD));

  const swapped = fixture({ labels: [MAINTAINER, READY], action: 'labeled', eventLabel: READY });
  await swapped.run();
  assert.ok(swapped.comments.some(comment => comment.body === marker(HEAD, 2)));
  swapped.pr.labels = [{ name: READY }];
  swapped.context.payload.action = 'unlabeled';
  swapped.context.payload.label.name = MAINTAINER;
  swapped.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  assert.deepEqual(await swapped.run(), [READY]);
});

test('modified or deleted signal workflow invalidates readiness immediately while a late old signal preserves reapplied readiness', async () => {
  const tamperedLabelRun = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    tamperedSignal: true, now: Date.parse('2026-11-28T01:01:00Z') });
  assert.deepEqual(await tamperedLabelRun.run(), [MAINTAINER]);

  const tamperedActivityRun = fixture({ labels: [READY], action: 'unlabeled', eventLabel: MAINTAINER,
    tamperedSignal: true, now: Date.parse('2026-11-28T04:01:00Z'), timeline: [labelEvent(READY, '04:00')] });
  tamperedActivityRun.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  assert.deepEqual(await tamperedActivityRun.run(), [MAINTAINER]);

  const deletedWorkflowRun = fixture({ labels: [READY], action: 'unlabeled', eventLabel: MAINTAINER,
    contentByRef: { [HEAD]: 404, ['0'.repeat(40)]: signalBlob },
    now: Date.parse('2026-11-28T04:01:00Z'), timeline: [labelEvent(READY, '04:00')] });
  deletedWorkflowRun.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  assert.deepEqual(await deletedWorkflowRun.run(), [MAINTAINER]);

  // After READY is reapplied on the same head, a late old READY signal must not revoke the newer READY label.
  const lateOldSignal = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventAt: '2026-11-28T03:00:00Z',
    now: Date.parse('2026-11-28T04:01:00Z'),
    timeline: [
      labelEvent(READY, '03:00', { id: 1 }),
      { id: 2, event: 'unlabeled', label: { name: READY }, actor: { login: 'labeler' }, created_at: '2026-11-28T03:30:00Z' },
      labelEvent(READY, '04:00', { id: 3 }),
    ] });
  assert.deepEqual(await lateOldSignal.run(), [READY]);
  assert.equal(lateOldSignal.writes.length, 0);
});

test('missing readiness confirmation expires or fails on explicit dispatch, and recorded old head has no grace', async () => {
  const expired = fixture({ labels: [READY], now: Date.parse('2026-11-28T04:11:00Z'),
    timeline: [labelEvent(READY, '04:00')] });
  expired.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  assert.deepEqual(await expired.run(), [MAINTAINER]);
  const manualDispatch = fixture({ eventName: 'workflow_dispatch', labels: [READY],
    now: Date.parse('2026-11-28T04:01:00Z'), timeline: [labelEvent(READY, '04:00')] });
  assert.deepEqual(await manualDispatch.run(), [MAINTAINER]);
  const superseded = fixture({ labels: [READY], now: Date.parse('2026-11-28T04:01:00Z'),
    comments: [botRecord(marker(OLD))], timeline: [labelEvent(READY, '04:00')] });
  assert.deepEqual(await superseded.run(), [REVIEWABLE]);
});

test('accepted review head is recorded and only its superseded handoff is requeued', async () => {
  const accepted = fixture({ labels: [PROGRESS], action: 'labeled', eventLabel: PROGRESS });
  assert.deepEqual(await accepted.run(), [PROGRESS]);
  assert.equal(accepted.comments[0].body, progressMarker(HEAD));
  for (const eventName of ['issue_comment', 'workflow_dispatch', 'workflow_run']) {
    const f = fixture({ labels: [PROGRESS], eventName, action: 'synchronize',
      comments: [botRecord(progressMarker(OLD))] });
    assert.deepEqual(await f.run(), [REVIEWABLE]);
    assert.equal(f.comments.length, 0);
  }
  const newer = fixture({ labels: [PROGRESS], comments: [botRecord(progressMarker(OLD))],
    timeline: [labelEvent(PROGRESS, '04:00', { id: 2 })] });
  assert.deepEqual(await newer.run(), [PROGRESS]);
});

test('an approval on a revised head can withdraw the active automated changes request', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', reviews: [
    review('CHANGES_REQUESTED', { commit_id: OLD }),
    review('APPROVED', { id: 11, submitted_at: '2026-11-28T04:00:00Z' }),
  ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('unrelated dismissals and manual author questions cannot be cleared by withdrawal', async () => {
  const dismissed = fixture({ labels: [AUTHOR], reviews: [review('DISMISSED')], timeline: [
    labelEvent(AUTHOR, '03:00', { actor: { login: 'github-actions[bot]' } }),
    { event: 'review_dismissed', created_at: '2026-11-28T04:00:00Z',
      dismissed_review: { review_id: 10, state: 'approved' } },
  ] });
  assert.deepEqual(await dismissed.run(), [AUTHOR]);
  const manual = fixture({ labels: [AUTHOR], timeline: [labelEvent(AUTHOR, '03:00')], reviews: [
    review('CHANGES_REQUESTED'), review('APPROVED',
      { id: 11, submitted_at: '2026-11-28T04:00:00Z' }),
  ] });
  assert.deepEqual(await manual.run(), [AUTHOR]);
});

test('BEHIND revokes readiness while CLEAN and UNSTABLE preserve it', async () => {
  for (const [mergeStateStatus, expected] of [
    ['BEHIND', MAINTAINER],
    ['CLEAN', READY],
    ['UNSTABLE', READY],
  ]) {
    const f = fixture({ labels: [READY], comments: [botRecord(marker(HEAD))],
      merge: { mergeStateStatus } });
    assert.deepEqual(await f.run(), [expected]);
  }
});

test('new parallel feedback does not erase an earlier author answer awaiting verification', async () => {
  const f = fixture({ labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '04:00')],
    comments: [{ user: { login: 'author' }, body: 'Please verify.',
      created_at: '2026-11-28T03:00:00Z' }], reviews: [review('CHANGES_REQUESTED'),
      review('COMMENTED', { id: 11, user: { login: 'other' },
        submitted_at: '2026-11-28T05:00:00Z' })] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('withdrawing one blocking opinion leaves another unanswered request with author', async () => {
  const f = fixture({ labels: [AUTHOR], reviews: [review('CHANGES_REQUESTED'),
    review('CHANGES_REQUESTED', { id: 11, user: { login: 'other' } }),
    review('APPROVED', { id: 12, submitted_at: '2026-11-28T04:00:00Z' })] });
  assert.deepEqual(await f.run(), [AUTHOR]);
});


test('a delayed unauthorized label application cannot undo a newer authorized readiness', async () => {
  const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventAt: '2026-11-28T01:00:00Z', comments: [botRecord(marker(HEAD))],
    timeline: [labelEvent(READY, '03:00', { actor: { login: 'maintainer' } })],
    permission: 'triage', permissionByUser: { maintainer: 'write' } });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.writes.length, 0);
});


test('ASF activity signals collect closed PRs and execute cleanup', async () => {
  const f = fixture({ state: 'closed', labels: [READY], comments: [botRecord(marker(HEAD))],
    associatedPrs: [{ number: 1, state: 'closed', base: { repo: { full_name: 'apache/brpc' } } }],
    payload: { workflow_run: { name: 'PR activity signal', event: 'pull_request',
      path: '.github/workflows/pr-review-signal.yml', head_sha: HEAD, pull_requests: [] } } });
  assert.deepEqual(await collect(f), [1]);
  assert.deepEqual(await f.run(), []);
  assert.equal(f.comments.length, 0);
  f.context.payload.workflow_run.event = 'push';
  assert.deepEqual(await collect(f), []);
});

test('readiness confirmation is bound to its label application, including during conflicts', async () => {
  for (const labels of [[READY], [READY, MAINTAINER]]) {
    const f = fixture({ labels, eventName: 'workflow_dispatch', permission: 'triage',
      comments: [botRecord(marker(HEAD, 1))], timeline: [
        labelEvent(READY, '01:00', { id: 1, actor: { login: 'old-maintainer' } }),
        labelEvent(READY, '03:00', { id: 2, actor: { login: 'triager' } }),
      ] });
    if (labels.length > 1) {
      await f.run();
      f.pr.labels = [{ name: READY }];
    }
    assert.deepEqual(await f.run(), [MAINTAINER]);
  }
  const legacy = fixture({ labels: [READY], eventName: 'workflow_dispatch', comments: [
    botRecord(`<!-- pr-status-label:ready-to-merge sha=${HEAD} -->`),
  ] });
  assert.deepEqual(await legacy.run(), [MAINTAINER]);
});

test('superseded head classification consumes existing reviews before writing a queue label', async () => {
  for (const oldState of [PROGRESS, READY]) {
    for (const [state, expected] of [
      ['CHANGES_REQUESTED', AUTHOR], ['COMMENTED', MAINTAINER], ['APPROVED', MAINTAINER],
    ]) {
      const f = fixture({ labels: [oldState], eventName: 'workflow_dispatch',
        comments: [botRecord(oldState === READY ? marker(OLD) : progressMarker(OLD))],
        reviews: [review(state)] });
      assert.deepEqual(await f.run(), [expected]);
      assert.ok(!f.writes.some(write => write[0] === 'add' && write[1] === REVIEWABLE));
    }
  }
});

test('new formal changes requests take precedence over a failing merge-readiness decision', async () => {
  const f = fixture({ labels: [READY], comments: [botRecord(marker(HEAD))],
    reviews: [review('CHANGES_REQUESTED')],
    merge: { reviewDecision: 'CHANGES_REQUESTED', mergeStateStatus: 'BLOCKED' } });
  assert.deepEqual(await f.run(), [AUTHOR]);
  assert.deepEqual(f.writes.filter(write => write[0] === 'add'), [['add', AUTHOR]]);
});

test('a thread reply can answer only the review owning its parent thread', async () => {
  const requests = [review('CHANGES_REQUESTED'), review('CHANGES_REQUESTED',
    { id: 11, user: { login: 'second-reviewer' } })];
  const roots = [
    { id: 101, pull_request_review_id: 10, user: { login: 'reviewer' }, body: 'First request.' },
    { id: 102, pull_request_review_id: 11, user: { login: 'second-reviewer' }, body: 'Second request.' },
  ];
  for (const [parents, expected] of [[[101], AUTHOR], [[101, 102], MAINTAINER]]) {
    const f = fixture({ labels: [AUTHOR], reviews: requests, threadReplies: [...roots,
      ...parents.map((id, i) => ({ id: 200 + i, in_reply_to_id: id,
        user: { login: 'author' }, body: 'Please verify.', created_at: '2026-11-28T04:00:00Z' })),
    ] });
    assert.deepEqual(await f.run(), [expected]);
  }
  const general = fixture({ labels: [AUTHOR], reviews: requests, comments: [
    { user: { login: 'author' }, body: 'Please verify.', created_at: '2026-11-28T04:00:00Z' },
  ] });
  assert.deepEqual(await general.run(), [AUTHOR]);
});

test('a delayed lifecycle signal records its original accepted head before classifying the new one', async () => {
  const f = fixture({ labels: [PROGRESS], action: 'labeled', eventLabel: PROGRESS,
    eventHead: OLD, reviews: [review('CHANGES_REQUESTED')] });
  assert.deepEqual(await f.run(), [AUTHOR]);
  assert.ok(f.writes.some(write => write[0] === 'comment' && write[1] === progressMarker(OLD)));
  assert.equal(f.comments.length, 0);
});

test('lifecycle confirmation rejects wrong actors, unrelated PR associations and stale runs', async () => {
  for (const alter of [
    run => { run.actor = { login: 'other' }; },
    run => { run.display_title = `PR label #1 ${READY} sha=${HEAD} at=2026-11-28T01:02:00Z`; },
    run => { run.pull_requests[0].number = 2; },
    run => { run.path = '.github/workflows/other.yml'; },
  ]) {
    const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY });
    alter(f.context.payload.workflow_run);
    assert.deepEqual(await f.run(), [MAINTAINER]);
    assert.equal(f.comments.length, 0);
  }
});

test('required checks prefer a populated test-merge rollup and otherwise use the head', async () => {
  const mergeSha = 'c'.repeat(40);
  for (const [count, headState, mergeState, expected, checked] of [
    [1, 'FAILURE', 'SUCCESS', READY, mergeSha],
    [1, 'SUCCESS', 'FAILURE', MAINTAINER, mergeSha],
    [0, 'FAILURE', 'SUCCESS', MAINTAINER, HEAD],
  ]) {
    const f = fixture({ labels: [READY], comments: [botRecord(marker(HEAD))],
      merge: { potentialMergeCommit: { oid: mergeSha,
        statusCheckRollup: { contexts: { totalCount: count } } } },
      checksBySha: {
        [HEAD]: [{ isRequired: true, state: headState }],
        [mergeSha]: [{ isRequired: true, state: mergeState }],
      } });
    assert.deepEqual(await f.run(), [expected]);
    assert.deepEqual(f.checkShas, [checked]);
  }
});

test('missing review identities cannot crash grouping of historical opinions', async () => {
  const f = fixture({ labels: [PROGRESS], reviews: [review('APPROVED', { user: null }),
    review('COMMENTED', { id: 11 })] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('post-write reconciliation removes its own label while preserving a concurrent manual handoff', async () => {
  const f = fixture({ onAdd(pr) { pr.labels.push({ name: BLOCKED }); } });
  assert.deepEqual(await f.run(), [BLOCKED]);
  assert.ok(f.writes.some(write => write[0] === 'remove' && write[1] === REVIEWABLE));
});

test('a modified or deleted signal definition cannot authenticate even an otherwise valid title', async () => {
  for (const options of [
    { tamperedSignal: true },
    { contentError: 404 },
    { base: { ref: 'release-1.0', sha: '1'.repeat(40) },
      contentByRef: { [HEAD]: 'old-blob', ['1'.repeat(40)]: 'old-blob', ['0'.repeat(40)]: 'old-blob' } },
    { base: { ref: 'release-1.0', sha: '1'.repeat(40) },
      contentByRef: { [HEAD]: signalBlob, ['1'.repeat(40)]: 'modified-base-blob', ['0'.repeat(40)]: signalBlob } },
  ]) {
    const f = fixture({ ...options, labels: [READY], action: 'labeled', eventLabel: READY });
    assert.deepEqual(await f.run(), [MAINTAINER]);
    assert.equal(f.comments.length, 0);
  }
});

test('un-rebased PRs that did not modify the signal workflow still confirm labels', async () => {
  const mergeBaseSha = 'd'.repeat(40);
  for (const blob of [404, 'older-default-blob']) {
    const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY, mergeBaseSha,
      contentByRef: { [HEAD]: blob, [mergeBaseSha]: blob } });
    assert.deepEqual(await f.run(), [READY]);
    assert.equal(f.comments[0].body, marker(HEAD));
  }
});

test('triage reviewers record review-in-progress head while ready-to-merge still needs write permission', async () => {
  const f = fixture({ labels: [PROGRESS], action: 'labeled', eventLabel: PROGRESS,
    eventHead: OLD, permission: 'triage' });
  assert.deepEqual(await f.run(), [REVIEWABLE]);
  assert.ok(f.writes.some(write => write[0] === 'comment' && write[1] === progressMarker(OLD)));
});

test('label confirmation tolerates small PR updated_at drift without accepting stale runs', async () => {
  const ok = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventAt: '2026-11-28T01:00:02Z' });
  assert.deepEqual(await ok.run(), [READY]);
  assert.equal(ok.comments[0].body, marker(HEAD));
  const stale = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventAt: '2026-11-28T00:59:59Z' });
  assert.deepEqual(await stale.run(), [MAINTAINER]);
  assert.equal(stale.comments.length, 0);
});

test('fork workflow_run collection verifies commit associations and search candidates', async () => {
  const forkLabel = fixture({ eventName: 'workflow_run', associatedPrError: 422, pullsByHead: {
    'contrib:fix': [
      { number: 10, state: 'closed', head: { sha: 'c'.repeat(40) } },
      { number: 20, state: 'open', head: { sha: HEAD } },
      { number: 21, state: 'open', head: { sha: 'd'.repeat(40) } },
    ],
  }, commitsByPr: {
    20: [{ sha: OLD }, { sha: HEAD }],
    21: [{ sha: 'd'.repeat(40) }],
  }, payload: { pull_request: undefined, workflow_run: {
    name: 'PR label signal', event: 'pull_request', path: '.github/workflows/pr-label-signal.yml',
    head_sha: OLD, head_branch: 'fix', head_repository: { owner: { login: 'contrib' } },
    pull_requests: [],
  } } });
  assert.deepEqual(await collect(forkLabel), [20]);

  const forkClosed = fixture({ eventName: 'workflow_run', associatedPrError: 404, pullsByHead: {
    'contrib:done': [{ number: 30, state: 'closed', head: { sha: HEAD } }],
  }, payload: { pull_request: undefined, workflow_run: {
    name: 'PR activity signal', event: 'pull_request',
    head_sha: HEAD, head_branch: 'done', head_repository: { full_name: 'contrib/brpc' },
    pull_requests: [],
  } } });
  assert.deepEqual(await collect(forkClosed), [30]);

  const forkReview = fixture({ eventName: 'workflow_run', openPrs: [
    { number: 40, state: 'open', head: { sha: HEAD } },
    { number: 41, state: 'open', head: { sha: OLD } },
  ], payload: { pull_request: undefined, workflow_run: {
    name: 'PR activity signal', event: 'pull_request',
    path: '.github/workflows/pr-review-signal.yml',
    head_sha: HEAD, head_branch: 'fix', head_repository: { owner: { login: 'apache' } },
    pull_requests: [],
  } } });
  assert.deepEqual(await collect(forkReview), [40]);

  const searchActivity = fixture({ eventName: 'workflow_run',
    searchItems: [{ number: 50 }, { number: 51 }, { number: 52 }],
    pullsByNumber: {
      50: { number: 50, head: { sha: OLD }, base: { repo: { full_name: 'apache/brpc' } } },
      51: { number: 51, head: { sha: HEAD }, base: { repo: { full_name: 'apache/brpc' } } },
      52: { number: 52, head: { sha: OLD }, base: { repo: { full_name: 'other/brpc' } } },
    },
    commitsByPr: { 51: [{ sha: HEAD }] },
    payload: { pull_request: undefined, workflow_run: {
      name: 'PR activity signal', event: 'pull_request',
      path: '.github/workflows/pr-review-signal.yml',
      head_sha: OLD, pull_requests: [],
    } } });
  assert.deepEqual(await collect(searchActivity), [50]);

  const searchLabel = fixture({ eventName: 'workflow_run', searchItems: [{ number: 50 }],
    pullsByNumber: {
      50: { number: 50, head: { sha: OLD }, base: { repo: { full_name: 'apache/brpc' } } },
    },
    payload: { pull_request: undefined, workflow_run: {
      name: 'PR label signal', event: 'pull_request', path: '.github/workflows/pr-label-signal.yml',
      head_sha: OLD, pull_requests: [],
    } } });
  assert.deepEqual(await collect(searchLabel), []);

  const skipped = fixture({ eventName: 'workflow_run', payload: { pull_request: undefined,
    workflow_run: { name: 'PR label signal', event: 'pull_request', conclusion: 'skipped',
      path: '.github/workflows/pr-label-signal.yml', head_sha: HEAD,
      pull_requests: [{ number: 1, base: { repo: { full_name: 'apache/brpc' } } }] } } });
  assert.deepEqual(await collect(skipped), []);
});

test('dismissed-only reviews on a superseded head requeue and deleted PR authors do not crash', async () => {
  const f = fixture({ labels: [PROGRESS], eventName: 'workflow_dispatch', author: null,
    comments: [botRecord(progressMarker(OLD)),
      { user: null, body: 'Orphaned comment', created_at: '2026-11-28T04:00:00Z' }],
    reviews: [review('DISMISSED')] });
  assert.deepEqual(await f.run(), [REVIEWABLE]);
});

test('an approval on an older head cannot override a current-head changes request', async () => {
  const reviews = [
    review('CHANGES_REQUESTED', { id: 10, commit_id: HEAD, submitted_at: '2026-11-28T02:00:00Z' }),
    review('APPROVED', { id: 11, commit_id: OLD, submitted_at: '2026-11-28T03:00:00Z' }),
  ];
  assert.deepEqual(await fixture(signalOptions(reviews)).run(), [AUTHOR]);
  const staying = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', reviews: [
    ...reviews,
    review('COMMENTED', { id: 12, user: { login: 'other' }, submitted_at: '2026-11-28T04:00:00Z' }),
  ] });
  assert.deepEqual(await staying.run(), [AUTHOR]);
});


test('unknown mergeability does not preserve ready-to-merge', async () => {
  const f = fixture({ labels: [READY], merge: { mergeStateStatus: 'UNKNOWN' },
    comments: [botRecord(marker(HEAD))] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('a reapplied label on the same head is not removed using a stale cached handoff', async () => {
  const timeline = [labelEvent(PROGRESS, '01:00', { id: 1 })];
  const f = fixture(signalOptions([review('COMMENTED')], { timeline, onRead(_pr, count) {
    if (count === 2) timeline.push(labelEvent(PROGRESS, '02:30', { id: 2 }));
  } }));
  assert.deepEqual(await f.run(), [PROGRESS]);
  assert.equal(f.writes.length, 0);
});

test('an automated ready-for-review request on the same head is not overwritten by an earlier review', async () => {
  const f = fixture({ eventName: 'workflow_dispatch', labels: [REVIEWABLE],
    timeline: [labelEvent(REVIEWABLE, '03:00', { actor: { login: 'github-actions[bot]' } })],
    reviews: [review('APPROVED', { submitted_at: '2026-11-28T01:00:00Z' })] });
  assert.deepEqual(await f.run(), [REVIEWABLE]);
  assert.equal(f.writes.length, 0);
});

test('post-write recheck recovers activity that raced an automatic label write without overriding manual handoffs', async () => {
  const missedReview = fixture({ onAdd(_pr, { reviews }) {
    if (!reviews.length) reviews.push(review('COMMENTED', { id: 21, submitted_at: '2026-11-28T05:59:59Z' }));
  } });
  assert.deepEqual(await missedReview.run(), [MAINTAINER]);

  const missedRequest = fixture(signalOptions([review('COMMENTED')], { onAdd(_pr, { reviews }) {
    if (reviews.length === 1) {
      reviews.push(review('CHANGES_REQUESTED', { id: 22, user: { login: 'other' },
        submitted_at: '2026-11-28T05:59:59Z' }));
    }
  } }));
  assert.deepEqual(await missedRequest.run(), [AUTHOR]);

  const missedReply = fixture(signalOptions([review('CHANGES_REQUESTED')], { onAdd(_pr, { comments }) {
    if (!comments.length) {
      comments.push({ id: 50, user: { login: 'author' }, body: 'Fixed before label write.',
        created_at: '2026-11-28T05:59:59Z' });
    }
  } }));
  assert.deepEqual(await missedReply.run(), [MAINTAINER]);

  const manualCutoff = fixture({ eventName: 'workflow_dispatch', labels: [AUTHOR],
    timeline: [labelEvent(AUTHOR, '03:00', { actor: { login: 'maintainer' } })],
    reviews: [review('CHANGES_REQUESTED', { submitted_at: '2026-11-28T02:00:00Z' })],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Old reply before manual send-back.',
      created_at: '2026-11-28T02:30:00Z' }] });
  assert.deepEqual(await manualCutoff.run(), [AUTHOR]);
});

test('post-write recheck aborts when a newer manual handoff replaces the written state or event ID', async () => {
  for (const [nextLabel, expected] of [[PROGRESS, PROGRESS], [MAINTAINER, MAINTAINER]]) {
    const timeline = [labelEvent(PROGRESS, '01:00', { id: 1 })];
    const f = fixture(signalOptions([review('COMMENTED')], {
      timeline,
      onAdd(_pr, { reviews }) {
        if (reviews.length === 1) {
          reviews.push(review('CHANGES_REQUESTED', { id: 22, user: { login: 'other' },
            submitted_at: '2026-11-28T05:59:59Z' }));
        }
      },
      onRead(pr, count) {
        if (count === 5) {
          pr.labels = [{ name: nextLabel }];
          timeline.push(labelEvent(nextLabel, '06:01', { id: 99, actor: { login: 'maintainer' } }));
        }
      },
    }));
    assert.deepEqual(await f.run(), [expected]);
    assert.deepEqual(f.writes.filter(write => write[0] === 'add'), [['add', MAINTAINER]]);
  }
});

test('a thread reply matches renewed changes requests added to the same thread before the reply', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', reviews: [
    review('CHANGES_REQUESTED', { id: 10, submitted_at: '2026-11-28T02:00:00Z' }),
    review('CHANGES_REQUESTED', { id: 20, submitted_at: '2026-11-28T04:00:00Z' }),
  ], timeline: [labelEvent(AUTHOR, '04:05', { actor: { login: 'github-actions[bot]' } })],
  threadReplies: [
    { id: 101, pull_request_review_id: 10, user: { login: 'reviewer' }, body: 'First issue.',
      created_at: '2026-11-28T02:00:00Z' },
    { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Tried fixing.',
      created_at: '2026-11-28T03:00:00Z' },
    { id: 103, in_reply_to_id: 101, pull_request_review_id: 20, user: { login: 'reviewer' },
      body: 'Still broken here.', created_at: '2026-11-28T04:00:00Z' },
    { id: 104, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed properly now.',
      created_at: '2026-11-28T05:00:00Z' },
  ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('earlier responses to reviewer A survive a later request from reviewer B across automatic handoffs', async () => {
  const reviews = [
    review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
    review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T04:00:00Z' }),
  ];
  const comments = [{ id: 50, user: { login: 'author' }, body: 'Answered A.',
    created_at: '2026-11-28T03:00:00Z' }];
  const timeline = [labelEvent(AUTHOR, '04:05', { actor: { login: 'github-actions[bot]' } })];
  const waitingForB = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', reviews, comments, timeline });
  assert.deepEqual(await waitingForB.run(), [AUTHOR]);

  const answeredBoth = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', reviews, comments, timeline,
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Please change B.',
        created_at: '2026-11-28T04:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Answered B.',
        created_at: '2026-11-28T05:00:00Z' },
    ] });
  assert.deepEqual(await answeredBoth.run(), [MAINTAINER]);
});

test('pre-handoff changes requests do not replay over explicit maintainer or review handoffs', async () => {
  for (const state of [MAINTAINER, PROGRESS, REVIEWABLE]) {
    const f = fixture({ labels: [state], eventName: 'workflow_dispatch',
      timeline: [labelEvent(state, '03:00')],
      reviews: [
        review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
        review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:05:00Z' }),
        review('COMMENTED', { id: 12, user: { login: 'rev-c' }, submitted_at: '2026-11-28T04:00:00Z' }),
      ],
      comments: [{ id: 50, user: { login: 'author' }, body: 'Answered both.', created_at: '2026-11-28T02:30:00Z' }] });
    assert.deepEqual(await f.run(), [MAINTAINER]);
  }
});

test('manual awaiting-author handoff preserves earlier answers to pre-existing formal requests', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:00', { actor: { login: 'maintainer' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('COMMENTED', { id: 20, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:00:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T01:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T01:10:00Z' },
      { id: 201, pull_request_review_id: 20, user: { login: 'rev-b' }, body: 'Question B?', created_at: '2026-11-28T02:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Answer B.', created_at: '2026-11-28T02:10:00Z' },
    ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('post-write recheck after awaiting-author recovers racing approval and dismissal withdrawals', async () => {
  const approvedRace = fixture(signalOptions([review('CHANGES_REQUESTED')], {
    onAdd(_pr, { reviews }) {
      if (reviews.length === 1) {
        reviews.push(review('APPROVED', { id: 11, submitted_at: '2026-11-28T05:59:59Z' }));
      }
    },
  }));
  assert.deepEqual(await approvedRace.run(), [MAINTAINER]);

  const dismissedRace = fixture(signalOptions([review('CHANGES_REQUESTED')], {
    onAdd(_pr, { reviews, timeline }) {
      if (reviews[0].state === 'CHANGES_REQUESTED') {
        reviews[0].state = 'DISMISSED';
        timeline.push({ id: 88, event: 'review_dismissed', created_at: '2026-11-28T05:59:59Z',
          dismissed_review: { review_id: 10, state: 'changes_requested' } });
      }
    },
  }));
  assert.deepEqual(await dismissedRace.run(), [MAINTAINER]);
});

test('standalone author root inline diff notes do not advance manual awaiting-author', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:00', { actor: { login: 'maintainer' } })],
    threadReplies: [
      { id: 301, user: { login: 'author' }, body: 'Self note on diff.', created_at: '2026-11-28T03:00:00Z' },
    ] });
  assert.deepEqual(await f.run(), [AUTHOR]);
});

test('default branch workflow updated while signal was queued cannot confirm the older run', async () => {
  const oldCommit = 'f'.repeat(40);
  const f = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    baseWorkflowCommits: [{ sha: oldCommit }],
    contentByRef: { [HEAD]: 'old-blob', ['0'.repeat(40)]: 'old-blob', [oldCommit]: 'old-blob' } });
  assert.deepEqual(await f.run(), [MAINTAINER]);
  assert.equal(f.comments.length, 0);
});

test('backported commit matching an older merged PR still collects the source branch PR', async () => {
  const f = fixture({ eventName: 'workflow_run',
    associatedPrs: [{ number: 100, state: 'closed', base: { repo: { full_name: 'apache/brpc' } } }],
    pullsByHead: { 'contrib:release-1.10': [{ number: 200, state: 'open', head: { sha: HEAD } }] },
    payload: { pull_request: undefined, workflow_run: {
      name: 'PR label #200 status/ready-to-merge', event: 'pull_request',
      path: '.github/workflows/pr-label-signal.yml', head_sha: HEAD,
      head_branch: 'release-1.10', head_repository: { owner: { login: 'contrib' } },
      pull_requests: [],
    } } });
  assert.deepEqual(await collect(f), [100, 200]);
});

test('same-second multi-candidate label applications are rejected and confirmed event IDs are immutable', async () => {
  const ambiguous = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventHead: OLD, eventAt: '2026-11-28T01:00:00Z', timeline: [
      labelEvent(READY, '01:00', { id: 1 }),
      labelEvent(READY, '01:00', { id: 2 }),
    ] });
  assert.deepEqual(await ambiguous.run(), [MAINTAINER]);
  assert.equal(ambiguous.comments.length, 0);

  const protectedMarker = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventHead: OLD, comments: [botRecord(marker(HEAD, 1))],
    timeline: [labelEvent(READY, '01:00', { id: 1 })] });
  assert.deepEqual(await protectedMarker.run(), [READY]);
  assert.equal(protectedMarker.comments[0].body, marker(HEAD, 1));
});

test('a general comment posted while two requests were pending cannot retroactively answer one after the other approves', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:05', { actor: { login: 'github-actions[bot]' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:01:00Z' }),
      review('APPROVED', { id: 12, user: { login: 'rev-a' }, submitted_at: '2026-11-28T04:00:00Z' }),
    ],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Updated.', created_at: '2026-11-28T03:00:00Z' }] });
  assert.deepEqual(await f.run(), [AUTHOR]);
});

test('old-head change requests predating a later non-author handoff do not block a newer awaiting-author handoff', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '02:00', { id: 1 }),
      labelEvent(AUTHOR, '03:05', { id: 2, actor: { login: 'github-actions[bot]' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, commit_id: OLD, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: HEAD, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('head-change rollback preserves a label manually reapplied on the new head', async () => {
  const f = fixture({ onAdd(pr, { timeline }) {
    pr.head.sha = 'c'.repeat(40);
    timeline.push(labelEvent(REVIEWABLE, '06:01', { id: 99, actor: { login: 'maintainer' } }));
  } });
  assert.deepEqual(await f.run(), [REVIEWABLE]);
  assert.ok(!f.writes.some(write => write[0] === 'remove' && write[1] === REVIEWABLE));
});

test('same-second reviews use timeline order to distinguish post-handoff reviews from earlier ones', async () => {
  const after = fixture({ labels: [PROGRESS], eventName: 'workflow_dispatch',
    reviews: [review('COMMENTED', { id: 10, submitted_at: '2026-11-28T01:00:00Z' })],
    timeline: [
      labelEvent(PROGRESS, '01:00', { id: 1 }),
      { id: 10, event: 'reviewed', submitted_at: '2026-11-28T01:00:00Z' },
    ] });
  assert.deepEqual(await after.run(), [MAINTAINER]);

  const before = fixture({ labels: [PROGRESS], eventName: 'workflow_dispatch',
    reviews: [review('COMMENTED', { id: 10, submitted_at: '2026-11-28T01:00:00Z' })],
    timeline: [
      { id: 10, event: 'reviewed', submitted_at: '2026-11-28T01:00:00Z' },
      labelEvent(PROGRESS, '01:00', { id: 1 }),
    ] });
  assert.deepEqual(await before.run(), [PROGRESS]);
});

test('thread reply to a later-dismissed request still counts when attributing a subsequent general comment', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(AUTHOR, '02:05', { id: 1, actor: { login: 'github-actions[bot]' } }),
      { id: 2, event: 'review_dismissed', created_at: '2026-11-28T05:00:00Z',
        dismissed_review: { review_id: 10, state: 'changes_requested' } },
    ],
    reviews: [
      review('DISMISSED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:01:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T03:00:00Z' },
    ],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Fixed B as well.', created_at: '2026-11-28T04:00:00Z' }] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('same-head change requests predating a later non-author handoff do not block a newer awaiting-author handoff', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '02:00', { id: 1 }),
      labelEvent(AUTHOR, '03:05', { id: 2, actor: { login: 'github-actions[bot]' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, commit_id: HEAD, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: HEAD, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('ordinary lifecycle activity cannot rewrite a previous label confirmation for a newer head', async () => {
  const f = fixture({ labels: [PROGRESS], comments: [botRecord(progressMarker(OLD))] });
  f.context.payload.workflow_run.name = 'PR activity signal';
  f.context.payload.workflow_run.path = '.github/workflows/pr-review-signal.yml';
  f.context.payload.workflow_run.display_title = `PR label #1 ${PROGRESS} sha=${HEAD} at=2026-11-28T01:00:00Z`;
  assert.deepEqual(await f.run(), [REVIEWABLE]);
  assert.ok(!f.writes.some(write => write[0] === 'comment'));
});

test('blocked, draft, closed and manual-unlabel history does not erase carried-over awaiting-author requests', async () => {
  const blocked = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(AUTHOR, '01:10', { id: 1, actor: { login: 'github-actions[bot]' } }),
      { id: 2, event: 'unlabeled', label: { name: AUTHOR }, actor: { login: 'maintainer' }, created_at: '2026-11-28T02:00:00Z' },
      labelEvent(BLOCKED, '02:00', { id: 3, actor: { login: 'maintainer' } }),
      { id: 4, event: 'unlabeled', label: { name: BLOCKED }, actor: { login: 'maintainer' }, created_at: '2026-11-28T03:00:00Z' },
      labelEvent(AUTHOR, '03:00', { id: 5, actor: { login: 'maintainer' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T01:05:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T01:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await blocked.run(), [AUTHOR]);

  for (const resetEvent of ['convert_to_draft', 'closed']) {
    const reset = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
      timeline: [
        labelEvent(MAINTAINER, '01:30', { id: 1, actor: { login: 'maintainer' } }),
        { id: 2, event: resetEvent, created_at: '2026-11-28T02:00:00Z' },
        labelEvent(AUTHOR, '03:00', { id: 3, actor: { login: 'github-actions[bot]' } }),
      ],
      reviews: [
        review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
        review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:30:00Z' }),
      ],
      threadReplies: [
        { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T02:30:00Z' },
        { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
      ] });
    assert.deepEqual(await reset.run(), [AUTHOR]);
  }

  const manualUnlabel = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '01:30', { id: 1, actor: { login: 'maintainer' } }),
      { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'maintainer' }, created_at: '2026-11-28T02:00:00Z' },
      labelEvent(AUTHOR, '02:35', { id: 3, actor: { login: 'github-actions[bot]' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T02:30:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T02:30:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await manualUnlabel.run(), [AUTHOR]);

  const directSwap = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
      { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
      labelEvent(AUTHOR, '03:05', { id: 3, actor: { login: 'github-actions[bot]' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await directSwap.run(), [MAINTAINER]);
});

test('a post-write recheck transition into awaiting-author does not hide its racing request on later scans', async () => {
  const f = fixture({
    eventName: 'workflow_dispatch',
    reviews: [review('COMMENTED', { id: 9, user: { login: 'other' }, submitted_at: '2026-11-28T01:00:00Z' })],
    threadReplies: [
      { id: 901, pull_request_review_id: 9, user: { login: 'other' }, body: 'Nit.', created_at: '2026-11-28T01:00:00Z' },
    ],
    onAdd(_pr, { reviews }) {
      if (reviews.length === 1) {
        reviews.push(review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' },
          submitted_at: '2026-11-28T05:59:59Z' }));
      }
    },
  });
  assert.deepEqual(await f.run(), [AUTHOR]);
  // Author replies only on the unrelated COMMENTED thread; a later independent
  // scan must still treat racing rev-a (05:59:59) as unanswered.
  const followUp = fixture({
    labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: f.timeline,
    reviews: f.reviews,
    threadReplies: [
      { id: 901, pull_request_review_id: 9, user: { login: 'other' }, body: 'Nit.', created_at: '2026-11-28T01:00:00Z' },
      { id: 902, in_reply_to_id: 901, user: { login: 'author' }, body: 'Noted.', created_at: '2026-11-28T06:05:00Z' },
    ],
  });
  assert.deepEqual(await followUp.run(), [AUTHOR]);
});

test('non-author handoff boundary excludes earlier requests from regular-comment attribution while preserving old-head ambiguity', async () => {
  const afterHandoff = fixture({ labels: [MAINTAINER], eventName: 'workflow_dispatch',
    timeline: [labelEvent(MAINTAINER, '02:00', { id: 1 })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T03:30:00Z' }] });
  assert.deepEqual(await afterHandoff.run(), [MAINTAINER]);

  const oldHeadAmbiguous = fixture({ eventName: 'workflow_dispatch',
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, commit_id: OLD, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: HEAD, submitted_at: '2026-11-28T02:00:00Z' }),
    ],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Updated.', created_at: '2026-11-28T03:00:00Z' }] });
  assert.deepEqual(await oldHeadAmbiguous.run(), [AUTHOR]);
});

test('bounded post-write recheck handles chained races and warns with recovery window on failure or retry cap', async () => {
  const chained = fixture({
    now: Date.parse('2026-11-28T05:59:50Z'),
    onAdd(pr, { reviews, comments }) {
      const activeLabel = pr.labels.find(label => label.name.startsWith('status/'))?.name;
      if (activeLabel === REVIEWABLE && !reviews.length) {
        reviews.push(review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' },
          submitted_at: '2026-11-28T05:59:55Z' }));
      } else if (activeLabel === AUTHOR && !comments.length) {
        comments.push({ id: 50, user: { login: 'author' }, body: 'Fixed.',
          created_at: '2026-11-28T05:59:58Z' });
      }
    },
  });
  assert.deepEqual(await chained.run(), [MAINTAINER]);
  assert.equal(chained.warnings.length, 0);

  const recheckError = fixture({
    now: Date.parse('2026-11-28T05:59:50Z'),
    onListReviews(count) {
      if (count === 2) throw Object.assign(new Error('Service unavailable'), { status: 503 });
    },
  });
  await assert.rejects(recheckError.run(), /Service unavailable/);
  assert.equal(recheckError.warnings.length, 1);
  assert.match(recheckError.warnings[0], /PR #1.*status\/ready-for-review/);
  assert.match(recheckError.warnings[0], /\[2026-11-28T05:59:50\.000Z, 2026-11-28T06:00:00Z\]/);
  assert.match(recheckError.warnings[0], /Rerunning this job will not recover/);

  const postAddError = fixture({
    now: Date.parse('2026-11-28T05:59:50Z'),
    onRead(_pr, count) {
      if (count === 4) throw Object.assign(new Error('Bad gateway'), { status: 502 });
    },
  });
  await assert.rejects(postAddError.run(), /Bad gateway/);
  assert.equal(postAddError.warnings.length, 1);
  assert.match(postAddError.warnings[0], /PR #1.*status\/ready-for-review/);
  assert.match(postAddError.warnings[0], /Rerunning this job will not recover/);

  let step = 0;
  const retryCap = fixture({
    now: Date.parse('2026-11-28T05:59:50Z'),
    onAdd(pr, { reviews, comments }) {
      const activeLabel = pr.labels.find(label => label.name.startsWith('status/'))?.name;
      step += 1;
      if (activeLabel === REVIEWABLE || activeLabel === MAINTAINER) {
        reviews.push(review('CHANGES_REQUESTED', { id: 100 + step, user: { login: `rev-${step}` },
          submitted_at: `2026-11-28T05:59:5${Math.min(step, 9)}Z` }));
      } else if (activeLabel === AUTHOR) {
        comments.push({ id: 200 + step, user: { login: 'author' }, body: `Fixed ${step}.`,
          created_at: `2026-11-28T05:59:5${Math.min(step, 9)}Z` });
      }
    },
  });
  await retryCap.run();
  assert.equal(retryCap.warnings.length, 1);
  assert.match(retryCap.warnings[0], /reached the bounded retry limit/);
  assert.match(retryCap.warnings[0], /Rerunning this job will not recover/);
});

test('same-second thread reply ordering allows direct replies and blocks later or ambiguous renewed requests', async () => {
  const directSameSecond = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '03:05', { id: 1, actor: { login: 'github-actions[bot]' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await directSameSecond.run(), [MAINTAINER]);

  // Reply 102 at 03:00:00 must not answer renewed request 11 (comment 103) submitted afterward in 03:00:00.
  const renewedAfterReply = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:05', { id: 1, actor: { login: 'github-actions[bot]' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-a' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T03:00:00Z' },
      { id: 103, in_reply_to_id: 101, pull_request_review_id: 11, user: { login: 'rev-a' }, body: 'Still broken.', created_at: '2026-11-28T03:00:00Z' },
    ] });
  assert.deepEqual(await renewedAfterReply.run(), [AUTHOR]);

  // Ambiguous same-second sibling (e.g. drafted earlier with smaller ID, submitted at 03:00:00) stays unanswered.
  const ambiguousSibling = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:05', { id: 1, actor: { login: 'github-actions[bot]' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-a' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 100, in_reply_to_id: 101, pull_request_review_id: 11, user: { login: 'rev-a' }, body: 'Drafted earlier.', created_at: '2026-11-28T02:59:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T03:00:00Z' },
    ] });
  assert.deepEqual(await ambiguousSibling.run(), [AUTHOR]);

  // A follow-up reply in a later second answers the renewed request cleanly.
  const laterReply = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [labelEvent(AUTHOR, '02:05', { id: 1, actor: { login: 'github-actions[bot]' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-a' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 101, pull_request_review_id: 10, user: { login: 'rev-a' }, body: 'Fix A.', created_at: '2026-11-28T02:00:00Z' },
      { id: 102, in_reply_to_id: 101, user: { login: 'author' }, body: 'Fixed A.', created_at: '2026-11-28T03:00:00Z' },
      { id: 103, in_reply_to_id: 101, pull_request_review_id: 11, user: { login: 'rev-a' }, body: 'Still broken.', created_at: '2026-11-28T03:00:00Z' },
      { id: 104, in_reply_to_id: 101, user: { login: 'author' }, body: 'Really fixed now.', created_at: '2026-11-28T03:00:01Z' },
    ] });
  assert.deepEqual(await laterReply.run(), [MAINTAINER]);
});

test('multi-cycle automatic handoff chain carries an earlier manual boundary without resurrecting superseded requests', async () => {
  // Manual MAINTAINER at 02:00 supersedes rev-a (01:00). Subsequent automatic
  // transitions MAINTAINER -> AUTHOR (rev-b) -> MAINTAINER -> AUTHOR (rev-c)
  // must keep the 02:00 manual boundary so answering rev-b and rev-c advances.
  const timeline = [
    labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
    { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
    labelEvent(AUTHOR, '03:05', { id: 3, actor: { login: 'github-actions[bot]' } }),
    { id: 4, event: 'unlabeled', label: { name: AUTHOR }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:35:00Z' },
    labelEvent(MAINTAINER, '03:35', { id: 5, actor: { login: 'github-actions[bot]' } }),
    { id: 6, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T04:05:00Z' },
    labelEvent(AUTHOR, '04:05', { id: 7, actor: { login: 'github-actions[bot]' } }),
  ];
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', timeline,
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 12, user: { login: 'rev-c' }, submitted_at: '2026-11-28T04:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T03:30:00Z' },
      { id: 301, pull_request_review_id: 12, user: { login: 'rev-c' }, body: 'Fix C.', created_at: '2026-11-28T04:00:00Z' },
      { id: 302, in_reply_to_id: 301, user: { login: 'author' }, body: 'Fixed C.', created_at: '2026-11-28T04:30:00Z' },
    ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);

  // Undoing an accidentally added MAINTAINER while AUTHOR remained active must not create a boundary.
  const undoneConflict = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(AUTHOR, '01:10', { id: 1, actor: { login: 'github-actions[bot]' } }),
      labelEvent(MAINTAINER, '02:00', { id: 2, actor: { login: 'maintainer' } }),
      { id: 3, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'maintainer' }, created_at: '2026-11-28T02:00:05Z' },
      { id: 4, event: 'unlabeled', label: { name: AUTHOR }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
      labelEvent(AUTHOR, '03:05', { id: 5, actor: { login: 'github-actions[bot]' } }),
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await undoneConflict.run(), [AUTHOR]);
});

test('ambiguous addLabels failures reconcile persisted handoffs, warn when unverifiable, and stay quiet when unwritten', async () => {
  // Committed addLabels followed by 502 response still reconciles racing CHANGES_REQUESTED.
  let threwOnce = false;
  const committedThen502 = fixture(signalOptions([review('COMMENTED')], {
    now: Date.parse('2026-11-28T05:59:50Z'),
    onAdd(_pr, { reviews }) {
      if (!threwOnce) {
        threwOnce = true;
        reviews.push(review('CHANGES_REQUESTED', { id: 22, user: { login: 'other' },
          submitted_at: '2026-11-28T05:59:55Z' }));
        throw Object.assign(new Error('Bad gateway'), { status: 502 });
      }
    },
  }));
  assert.deepEqual(await committedThen502.run(), [AUTHOR]);
  assert.equal(committedThen502.warnings.length, 0);
  // A subsequent independent scan preserves AUTHOR rather than hiding the racing request.
  const rerun = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: committedThen502.timeline, reviews: committedThen502.reviews });
  assert.deepEqual(await rerun.run(), [AUTHOR]);

  // Committed addLabels + 502 response + follow-up read failure emits manual-recovery warning.
  const unverifiable = fixture(signalOptions([review('COMMENTED')], {
    now: Date.parse('2026-11-28T05:59:50Z'),
    onAdd() {
      throw Object.assign(new Error('Bad gateway on add'), { status: 502 });
    },
    onRead(_pr, count) {
      if (count === 4) throw Object.assign(new Error('Bad gateway on read'), { status: 502 });
    },
  }));
  await assert.rejects(unverifiable.run(), /Bad gateway on read/);
  assert.equal(unverifiable.warnings.length, 1);
  assert.match(unverifiable.warnings[0], /PR #1.*ambiguous addLabels outcome.*status\/awaiting-maintainer/);
  assert.match(unverifiable.warnings[0], /2026-11-28T05:59:50\.000Z/);
  assert.match(unverifiable.warnings[0], /Rerunning this job will not recover/);

  // Uncommitted addLabels failure verified absent on readPr rethrows without false-alarm warning.
  const unwritten = fixture({
    failBeforeAdd: Object.assign(new Error('Upstream timeout'), { status: 504 }),
  });
  await assert.rejects(unwritten.run(), /Upstream timeout/);
  assert.equal(unwritten.warnings.length, 0);

  // Delayed bot swap (>60s) and unwritten addLabels repaired by a later scan preserve the manual boundary.
  const delayedBotSwap = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
      { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
      { id: 3, event: 'labeled', label: { name: AUTHOR }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:06:01Z' },
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await delayedBotSwap.run(), [MAINTAINER]);

  // End-to-end: failed addLabels leaves PR unlabeled; author answers rev-b before repair;
  // unlabeled repair scan must recover the 02:00 manual boundary and apply MAINTAINER directly,
  // and a subsequent scan must preserve MAINTAINER.
  const failedSwap = fixture({ labels: [MAINTAINER], eventName: 'workflow_dispatch',
    timeline: [labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    failBeforeAdd: Object.assign(new Error('Upstream timeout'), { status: 504 }),
  });
  await assert.rejects(failedSwap.run(), /Upstream timeout/);
  assert.deepEqual(failedSwap.pr.labels, []);

  const unlabeledRepair = fixture({ labels: [], eventName: 'workflow_dispatch',
    now: Date.parse('2026-11-28T06:05:00Z'),
    timeline: failedSwap.timeline,
    reviews: failedSwap.reviews,
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T06:01:00Z' },
    ] });
  assert.deepEqual(await unlabeledRepair.run(), [MAINTAINER]);

  const postRepairScan = fixture({ labels: [MAINTAINER], eventName: 'workflow_dispatch',
    timeline: unlabeledRepair.timeline,
    reviews: unlabeledRepair.reviews,
    threadReplies: [
      { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Fix B.', created_at: '2026-11-28T03:00:00Z' },
      { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Fixed B.', created_at: '2026-11-28T06:01:00Z' },
    ] });
  assert.deepEqual(await postRepairScan.run(), [MAINTAINER]);

  // Failed AUTHOR addition followed by a head push before repair must still preserve
  // unanswered old-head requests within the recovered boundary (a push alone is not a reply).
  const failedAuthorAdd = fixture({ labels: [MAINTAINER], eventName: 'workflow_dispatch',
    timeline: [labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } })],
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, commit_id: OLD, submitted_at: '2026-11-28T01:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: OLD, submitted_at: '2026-11-28T03:00:00Z' }),
    ],
    failBeforeAdd: Object.assign(new Error('Upstream timeout'), { status: 504 }),
  });
  failedAuthorAdd.pr.head.sha = OLD;
  await assert.rejects(failedAuthorAdd.run(), /Upstream timeout/);
  assert.deepEqual(failedAuthorAdd.pr.labels, []);

  const repairAfterPush = fixture({ labels: [], eventName: 'workflow_dispatch',
    timeline: failedAuthorAdd.timeline,
    reviews: failedAuthorAdd.reviews });
  assert.deepEqual(await repairAfterPush.run(), [AUTHOR]);

  const scanAfterPushRepair = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch',
    timeline: repairAfterPush.timeline,
    reviews: repairAfterPush.reviews });
  assert.deepEqual(await scanAfterPushRepair.run(), [AUTHOR]);

  // Same after closed/reopen: closed cleanup is NOT a pending bot swap, so old-head requests do not resurrect.
  const reopenedAfterClose = fixture({ labels: [], eventName: 'workflow_dispatch',
    timeline: [
      labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
      { id: 2, event: 'closed', created_at: '2026-11-28T04:00:00Z' },
      { id: 3, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T04:01:00Z' },
      { id: 4, event: 'reopened', created_at: '2026-11-28T04:02:00Z' },
    ],
    reviews: [
      review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: OLD, submitted_at: '2026-11-28T03:00:00Z' }),
    ] });
  assert.deepEqual(await reopenedAfterClose.run(), [REVIEWABLE]);

  // Close/reopen or draft/ready_for_review without intervening cleanup retains the physical label;
  // a subsequent active bot swap whose addLabels fails before a push still preserves old-head requests.
  for (const [pauseEvent, resumeEvent] of [['closed', 'reopened'], ['convert_to_draft', 'ready_for_review']]) {
    const failedAfterResume = fixture({ labels: [MAINTAINER], eventName: 'workflow_dispatch',
      timeline: [
        labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
        { id: 2, event: pauseEvent, created_at: '2026-11-28T02:30:00Z' },
        { id: 3, event: resumeEvent, created_at: '2026-11-28T02:35:00Z' },
      ],
      reviews: [
        review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, commit_id: OLD, submitted_at: '2026-11-28T03:00:00Z' }),
      ],
      failBeforeAdd: Object.assign(new Error('Upstream timeout'), { status: 504 }),
    });
    failedAfterResume.pr.head.sha = OLD;
    await assert.rejects(failedAfterResume.run(), /Upstream timeout/);
    assert.deepEqual(failedAfterResume.pr.labels, []);

    const repairAfterResumePush = fixture({ labels: [], eventName: 'workflow_dispatch',
      timeline: failedAfterResume.timeline,
      reviews: failedAfterResume.reviews });
    assert.deepEqual(await repairAfterResumePush.run(), [AUTHOR]);
  }
});

test('undoing an accidental conflicting label restores the still-active manual handoff boundary', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', timeline: [
    labelEvent(MAINTAINER, '02:00', { id: 1, actor: { login: 'maintainer' } }),
    labelEvent(PROGRESS, '02:10', { id: 2, actor: { login: 'maintainer' } }),
    { id: 3, event: 'unlabeled', label: { name: PROGRESS }, actor: { login: 'maintainer' }, created_at: '2026-11-28T02:11:00Z' },
    { id: 4, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
    labelEvent(AUTHOR, '03:05', { id: 5, actor: { login: 'github-actions[bot]' } }),
  ], reviews: [
    review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T01:00:00Z' }),
    review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
  ], threadReplies: [
    { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Change B.', created_at: '2026-11-28T03:00:00Z' },
    { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Addressed B.', created_at: '2026-11-28T04:00:00Z' },
  ] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
});

test('failed superseded-head requeue retains the accepted head for recovery instead of reviving old requests', async () => {
  const failed = fixture({ labels: [PROGRESS], eventName: 'workflow_dispatch',
    comments: [botRecord(progressMarker(OLD))],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD })],
    failBeforeAdd: Object.assign(new Error('Requeue failed'), { status: 502 }),
  });
  await assert.rejects(failed.run(), /Requeue failed/);
  assert.deepEqual(failed.pr.labels, []);
  assert.equal(failed.comments[0].body, progressMarker(OLD));
  const repair = fixture({ labels: [], eventName: 'workflow_dispatch', comments: failed.comments,
    timeline: failed.timeline, reviews: failed.reviews });
  assert.deepEqual(await repair.run(), [REVIEWABLE]);
  assert.equal(repair.comments.length, 0);
});

test('undoing nested conflicting labels does not restore a boundary from an already-undone label', async () => {
  const f = fixture({ labels: [AUTHOR], eventName: 'workflow_dispatch', timeline: [
    labelEvent(MAINTAINER, '02:00', { id: 1 }),
    labelEvent(PROGRESS, '02:10', { id: 2 }),
    labelEvent(READY, '02:11', { id: 3 }),
    { id: 4, event: 'unlabeled', label: { name: PROGRESS }, actor: { login: 'labeler' }, created_at: '2026-11-28T02:12:00Z' },
    { id: 5, event: 'unlabeled', label: { name: READY }, actor: { login: 'labeler' }, created_at: '2026-11-28T02:13:00Z' },
    { id: 6, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'github-actions[bot]' }, created_at: '2026-11-28T03:05:00Z' },
    labelEvent(AUTHOR, '03:05', { id: 7, actor: { login: 'github-actions[bot]' } }),
  ], reviews: [
    review('CHANGES_REQUESTED', { id: 10, user: { login: 'rev-a' }, submitted_at: '2026-11-28T02:05:00Z' }),
    review('CHANGES_REQUESTED', { id: 11, user: { login: 'rev-b' }, submitted_at: '2026-11-28T03:00:00Z' }),
  ], threadReplies: [
    { id: 201, pull_request_review_id: 11, user: { login: 'rev-b' }, body: 'Change B.', created_at: '2026-11-28T03:00:00Z' },
    { id: 202, in_reply_to_id: 201, user: { login: 'author' }, body: 'Addressed B.', created_at: '2026-11-28T04:00:00Z' },
  ] });
  assert.deepEqual(await f.run(), [AUTHOR]);
});

test('successful and ambiguous writes wait for a new label event rather than using an older one', async () => {
  for (const oldActor of ['maintainer', 'github-actions[bot]']) {
    for (const ambiguous of [false, true]) {
      let injected = false;
      const f = fixture(signalOptions([review('COMMENTED')], { timeline: [
        labelEvent(MAINTAINER, '00:10', { id: 1, actor: { login: oldActor } }),
        { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: oldActor }, created_at: '2026-11-28T00:20:00Z' },
        labelEvent(PROGRESS, '01:00', { id: 3 }),
      ], onAdd(_pr, { reviews }) {
        if (injected) return;
        injected = true;
        reviews.push(review('CHANGES_REQUESTED', { id: 22, user: { login: 'other' }, submitted_at: '2026-11-28T05:59:59Z' }));
        if (ambiguous) throw Object.assign(new Error('Committed but response lost'), { status: 502 });
      } }));
      const paginate = f.github.paginate;
      let staleReads = 0;
      f.github.paginate = async (method, args) => {
        const result = await paginate(method, args);
        if (method === f.github.rest.issues.listEventsForTimeline && injected && staleReads++ < 2) {
          return result.filter(item => item.id <= 3);
        }
        return result;
      };
      assert.deepEqual(await f.run(), [AUTHOR]);
      assert.equal(f.warnings.length, 0);
    }
  }
});

test('persistently stale successful label reads report an affected recovery window', async () => {
  const f = fixture(signalOptions([review('COMMENTED')], { timeline: [
    labelEvent(MAINTAINER, '00:10', { id: 1, actor: { login: 'maintainer' } }),
    { id: 2, event: 'unlabeled', label: { name: MAINTAINER }, actor: { login: 'maintainer' }, created_at: '2026-11-28T00:20:00Z' },
    labelEvent(PROGRESS, '01:00', { id: 3 }),
  ] }));
  const paginate = f.github.paginate;
  f.github.paginate = async (method, args) => {
    const result = await paginate(method, args);
    if (method === f.github.rest.issues.listEventsForTimeline
        && f.writes.some(write => write[0] === 'add')) return result.filter(item => item.id <= 3);
    return result;
  };
  assert.deepEqual(await f.run(), [MAINTAINER]);
  assert.equal(f.warnings.length, 1);
  assert.match(f.warnings[0], /PR #1.*status\/awaiting-maintainer.*window/);
});

test('hourly recent-activity sweep selects bounded recently updated active PRs with fixed-hour buckets', async () => {
  const now = Date.parse('2026-11-28T10:07:00Z');
  const recentSweep = openPrs => fixture({ eventName: 'schedule',
    payload: { schedule: '7 * * * *' }, openPrs });
  const mixed = recentSweep([
    { number: 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T09:30:00Z' },
    { number: 2, labels: [{ name: AUTHOR }], updatedAt: '2026-11-28T08:00:00Z' }, // inclusive bucket boundary
    { number: 3, labels: [{ name: MAINTAINER }], updatedAt: '2026-11-28T07:59:59Z' }, // older than currentHour - 2
    { number: 4, labels: [{ name: BLOCKED }], updatedAt: '2026-11-28T10:00:00Z' },
    { number: 5, labels: [{ name: PROGRESS }], draft: true, updatedAt: '2026-11-28T10:00:00Z' },
    { number: 6, labels: [{ name: 'area/http' }], updatedAt: '2026-11-28T10:00:00Z' },
    { number: 7, labels: [{ name: READY }], updatedAt: '2026-11-28T09:50:00Z' },
  ]);
  assert.deepEqual(await collect({ ...mixed, now }), [2, 1, 7]);

  // Stops paginating once PRs are older than the lookback window.
  const manyOld = recentSweep([
    { number: 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T09:50:00Z' },
    ...Array.from({ length: 150 }, (_, i) => ({
      number: 10 + i, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T05:00:00Z',
    })),
  ]);
  assert.deepEqual(await collect({ ...manyOld, now }), [1]);
  assert.equal(manyOld.activeRecentQueries, 1);

  // Paginates beyond 100 recent PRs when all fall inside the lookback window.
  const manyRecent = recentSweep(Array.from({ length: 101 }, (_, i) => ({
    number: i + 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T09:50:00Z',
  })));
  const batch101 = await collect({ ...manyRecent, now });
  assert.equal(batch101.length, 10);
  assert.equal(manyRecent.activeRecentQueries, 2);

  // Covers an isolated burst of up to 20 PRs across its two hourly passes.
  const burst = recentSweep(Array.from({ length: 20 }, (_, i) => ({
    number: i + 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T09:40:00Z',
  })));
  const slot0 = await collect({ ...burst, now });
  const slot1 = await collect({ ...burst, now: now + 3600 * 1000 });
  assert.deepEqual(slot0, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
  assert.deepEqual(slot1, [20, 19, 18, 17, 16, 15, 14, 13, 12, 11]);

  // Adding new candidates in the next hour cannot cause the expiring bucket to repeat the same slice.
  const changingCount = [
    ...Array.from({ length: 11 }, (_, i) => ({
      number: i + 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T16:40:00Z',
    })),
  ];
  const scan17 = await collect({ ...recentSweep(changingCount), now: Date.parse('2026-11-30T17:07:00Z') });
  changingCount.push({ number: 12, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T17:40:00Z' });
  const scan18 = await collect({ ...recentSweep(changingCount), now: Date.parse('2026-11-30T18:07:00Z') });
  assert.equal(scan17.length, 10);
  assert.equal(scan18.length, 10);
  assert.ok(scan18.includes(11));
  assert.ok(scan18.includes(12));
  assert.equal(new Set([...scan17, ...scan18]).size, 12);

  // Sustained 10 PRs/hour across consecutive hours covers every PR via the 5+5 split.
  const sustained = [
    ...Array.from({ length: 10 }, (_, i) => ({ number: 101 + i, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T15:40:00Z' })),
    ...Array.from({ length: 10 }, (_, i) => ({ number: 201 + i, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T16:40:00Z' })),
    ...Array.from({ length: 10 }, (_, i) => ({ number: 301 + i, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T17:40:00Z' })),
  ];
  const h16 = await collect({ ...recentSweep(sustained.slice(0, 10)), now: Date.parse('2026-11-30T16:07:00Z') });
  const h17 = await collect({ ...recentSweep(sustained.slice(0, 20)), now: Date.parse('2026-11-30T17:07:00Z') });
  const h18 = await collect({ ...recentSweep(sustained), now: Date.parse('2026-11-30T18:07:00Z') });
  const h19 = await collect({ ...recentSweep(sustained), now: Date.parse('2026-11-30T19:07:00Z') });
  const covered = new Set([...h16, ...h17, ...h18, ...h19]);
  assert.equal(covered.size, 30);

  // Bot label writes from run 1 move updatedAt into a newer bucket, but must not
  // starve remaining expiring PRs (e.g. PR 11 out of 16) in run 2.
  const afterWrites = Array.from({ length: 16 }, (_, i) => ({
    number: i + 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T05:40:00Z',
  }));
  const run06 = await collect({ ...recentSweep(afterWrites), now: Date.parse('2026-11-30T06:07:00Z') });
  assert.deepEqual(run06, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
  for (const pr of afterWrites.slice(0, 10)) {
    pr.labels = [{ name: MAINTAINER }];
    pr.updatedAt = '2026-11-30T06:08:00Z';
    pr.lastLabel = { createdAt: '2026-11-30T06:08:00Z', actor: { login: 'github-actions' }, label: { name: MAINTAINER } };
  }
  const run07 = await collect({ ...recentSweep(afterWrites), now: Date.parse('2026-11-30T07:07:00Z') });
  assert.deepEqual(run07.slice(0, 6), [16, 15, 14, 13, 12, 11]);
  assert.equal(new Set([...run06, ...run07]).size, 16);

  // A subsequent non-bot update after the bot label write restores normal fresh priority.
  afterWrites[0].updatedAt = '2026-11-30T06:20:00Z';
  const run07WithNewActivity = await collect({ ...recentSweep(afterWrites), now: Date.parse('2026-11-30T07:07:00Z') });
  assert.deepEqual(run07WithNewActivity.slice(0, 7), [16, 15, 14, 13, 12, 11, 1]);

  // Current-hour updates (which still have two future scans) must not steal slots
  // from expiring candidates: 6 expiring PRs (11..16) + 5 current-hour PRs (1..5)
  // selects all 6 expiring PRs and defers one current-hour PR to the next hour.
  const currentVsExpiring = [
    ...Array.from({ length: 5 }, (_, i) => ({
      number: i + 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T18:03:00Z',
    })),
    ...Array.from({ length: 5 }, (_, i) => ({
      number: i + 6, labels: [{ name: MAINTAINER }], updatedAt: '2026-11-30T17:08:00Z',
      lastLabel: { createdAt: '2026-11-30T17:08:00Z', actor: { login: 'github-actions' }, label: { name: MAINTAINER } },
    })),
    ...Array.from({ length: 6 }, (_, i) => ({
      number: i + 11, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-30T16:40:00Z',
    })),
  ];
  const run18 = await collect({ ...recentSweep(currentVsExpiring), now: Date.parse('2026-11-30T18:07:00Z') });
  assert.deepEqual(run18, [16, 15, 14, 13, 12, 11, 1, 2, 3, 4]);
  const run19 = await collect({ ...recentSweep(currentVsExpiring), now: Date.parse('2026-11-30T19:07:00Z') });
  assert.ok(run19.includes(5));

  // Ready/cleanup cron uses the ready/cleanup path and unrecognized legacy crons return empty.
  const readyOnly = fixture({ eventName: 'schedule', payload: { schedule: '17 */4 * * *' },
    openPrs: [
      { number: 1, labels: [{ name: REVIEWABLE }], updatedAt: '2026-11-28T10:00:00Z' },
      { number: 2, labels: [{ name: READY }], updatedAt: '2026-11-28T01:00:00Z' },
    ] });
  assert.deepEqual(await collect({ ...readyOnly, now }), [2]);
  const legacy = fixture({ eventName: 'schedule', payload: { schedule: '17,47 * * * *' },
    openPrs: [{ number: 2, labels: [{ name: READY }], updatedAt: '2026-11-28T10:00:00Z' }] });
  assert.deepEqual(await collect({ ...legacy, now }), []);
});

test('delayed CHANGES_REQUESTED before a push without reply still transitions to awaiting-author', async () => {
  for (const state of [MAINTAINER, REVIEWABLE, PROGRESS]) {
    for (const trigger of [
      { eventName: 'workflow_run', action: 'synchronize' },
      { eventName: 'schedule', payload: { schedule: '7 * * * *' } },
    ]) {
      const f = fixture({ ...trigger, labels: [state],
        timeline: [labelEvent(state, '01:00')],
        reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })] });
      assert.deepEqual(await f.run(), [AUTHOR]);

      // Subsequent hourly scans keep awaiting-author until the author replies.
      const followup = fixture({ eventName: 'schedule', payload: { schedule: '7 * * * *' },
        labels: [AUTHOR], timeline: f.timeline, reviews: f.reviews });
      assert.deepEqual(await followup.run(), [AUTHOR]);
      assert.equal(followup.writes.length, 0);
    }
  }

  // If the author answered before pushing, awaiting-maintainer stays unchanged.
  const answeredBeforePush = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '01:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })],
    comments: [{ id: 50, user: { login: 'author' }, body: 'Fixed in the new commit.',
      created_at: '2026-11-28T02:05:00Z' }] });
  assert.deepEqual(await answeredBeforePush.run(), [MAINTAINER]);
  assert.equal(answeredBeforePush.writes.length, 0);

  // Old-head requests predating the current handoff or from outside reviewers must not trigger awaiting-author.
  const preHandoff = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '03:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })] });
  assert.deepEqual(await preHandoff.run(), [MAINTAINER]);
  assert.equal(preHandoff.writes.length, 0);

  const outsideReviewer = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], permission: 'none', timeline: [labelEvent(MAINTAINER, '01:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })] });
  assert.deepEqual(await outsideReviewer.run(), [MAINTAINER]);
  assert.equal(outsideReviewer.writes.length, 0);

  // Late old-head CHANGES_REQUESTED must not overwrite a review-in-progress or
  // ready-to-merge task explicitly bound to the current head, nor delete its record.
  for (const [state, record] of [[PROGRESS, progressMarker(HEAD)], [READY, marker(HEAD)]]) {
    for (const trigger of [
      { eventName: 'workflow_dispatch' },
      { eventName: 'schedule', payload: { schedule: '7 * * * *' } },
    ]) {
      const bound = fixture({ ...trigger, labels: [state],
        timeline: [labelEvent(state, '01:00')],
        comments: [botRecord(record)],
        reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })] });
      assert.deepEqual(await bound.run(), [state]);
      assert.equal(bound.writes.length, 0);
      assert.equal(bound.comments[0].body, record);
    }
  }

  // During a trusted pending ready-to-merge grace window, defer late old-head
  // CHANGES_REQUESTED so confirmation can still land, while acting on current-head feedback.
  const pendingGrace = fixture({ eventName: 'schedule', payload: { schedule: '7 * * * *' },
    labels: [READY], now: Date.parse('2026-11-28T04:01:00Z'),
    timeline: [labelEvent(READY, '04:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T04:00:30Z' })] });
  assert.deepEqual(await pendingGrace.run(), [READY]);
  assert.equal(pendingGrace.writes.length, 0);
  const confirmAfterGrace = fixture({ labels: [READY], action: 'labeled', eventLabel: READY,
    eventAt: '2026-11-28T04:00:00Z', now: Date.parse('2026-11-28T04:02:00Z'),
    timeline: [labelEvent(READY, '04:00')], reviews: pendingGrace.reviews });
  assert.deepEqual(await confirmAfterGrace.run(), [READY]);
  assert.equal(confirmAfterGrace.comments[0].body, marker(HEAD));

  const pendingCurrentHeadFeedback = fixture({ eventName: 'schedule', payload: { schedule: '7 * * * *' },
    labels: [READY], now: Date.parse('2026-11-28T04:01:00Z'),
    timeline: [labelEvent(READY, '04:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: HEAD, submitted_at: '2026-11-28T04:00:30Z' })] });
  assert.deepEqual(await pendingCurrentHeadFeedback.run(), [AUTHOR]);

  // Same pending grace protection for review-in-progress awaiting PR label signal.
  const pendingProgress = fixture({ eventName: 'schedule', payload: { schedule: '7 * * * *' },
    labels: [PROGRESS], now: Date.parse('2026-11-28T04:01:00Z'),
    timeline: [labelEvent(PROGRESS, '04:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: OLD, submitted_at: '2026-11-28T04:00:30Z' })] });
  assert.deepEqual(await pendingProgress.run(), [PROGRESS]);
  assert.equal(pendingProgress.writes.length, 0);
  const confirmProgress = fixture({ labels: [PROGRESS], action: 'labeled', eventLabel: PROGRESS,
    eventAt: '2026-11-28T04:00:00Z', now: Date.parse('2026-11-28T04:02:00Z'),
    timeline: [labelEvent(PROGRESS, '04:00')], reviews: pendingProgress.reviews });
  assert.deepEqual(await confirmProgress.run(), [PROGRESS]);
  assert.equal(confirmProgress.comments[0].body, progressMarker(HEAD));

  const pendingProgressCurrentHead = fixture({ eventName: 'schedule', payload: { schedule: '7 * * * *' },
    labels: [PROGRESS], now: Date.parse('2026-11-28T04:01:00Z'),
    timeline: [labelEvent(PROGRESS, '04:00')],
    reviews: [review('CHANGES_REQUESTED', { commit_id: HEAD, submitted_at: '2026-11-28T04:00:30Z' })] });
  assert.deepEqual(await pendingProgressCurrentHead.run(), [AUTHOR]);
});

test('delayed approval withdrawal before a push clears automated awaiting-author while keeping protections', async () => {
  const automatedTimeline = () => [labelEvent(AUTHOR, '02:30', { actor: { login: 'github-actions[bot]' } })];
  const withdrawnBeforePush = [
    review('CHANGES_REQUESTED', { id: 10, commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' }),
    review('APPROVED', { id: 11, commit_id: OLD, submitted_at: '2026-11-28T03:00:00Z' }),
  ];
  for (const trigger of [
    { eventName: 'workflow_run', action: 'synchronize' },
    { eventName: 'schedule', payload: { schedule: '7 * * * *' } },
  ]) {
    const f = fixture({ ...trigger, labels: [AUTHOR], timeline: automatedTimeline(),
      reviews: withdrawnBeforePush });
    assert.deepEqual(await f.run(), [MAINTAINER]);
  }

  // Another unanswered blocking request still keeps awaiting-author.
  const otherBlocking = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(), reviews: [
      ...withdrawnBeforePush,
      review('CHANGES_REQUESTED', { id: 12, user: { login: 'other' }, commit_id: OLD,
        submitted_at: '2026-11-28T02:10:00Z' }),
    ] });
  assert.deepEqual(await otherBlocking.run(), [AUTHOR]);
  assert.equal(otherBlocking.writes.length, 0);

  // Manual awaiting-author handoffs still require an author reply.
  const manual = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: [labelEvent(AUTHOR, '02:30')],
    reviews: withdrawnBeforePush });
  assert.deepEqual(await manual.run(), [AUTHOR]);
  assert.equal(manual.writes.length, 0);

  // Late approval on earlier commit A cannot clear a CHANGES_REQUESTED on commit B
  // even after a subsequent push to commit C (both with PR commit history and after force-push).
  const COMMIT_BASE = '0'.repeat(40);
  const COMMIT_A = '1'.repeat(40);
  const COMMIT_B = '2'.repeat(40);
  const linearCommits = [
    { sha: COMMIT_A, parents: [{ sha: COMMIT_BASE }] },
    { sha: COMMIT_B, parents: [{ sha: COMMIT_A }] },
    { sha: HEAD, parents: [{ sha: COMMIT_B }] },
  ];
  const staleApprovalReviews = [
    review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:00:00Z' }),
    review('APPROVED', { id: 11, commit_id: COMMIT_A, submitted_at: '2026-11-28T03:00:00Z' }),
  ];
  for (const commits of [linearCommits, [{ sha: HEAD, parents: [{ sha: COMMIT_BASE }] }]]) {
    const staleAfterPush = fixture({ eventName: 'workflow_run', action: 'synchronize',
      labels: [AUTHOR], timeline: automatedTimeline(), reviews: staleApprovalReviews,
      commitsByPr: { 1: commits } });
    assert.deepEqual(await staleAfterPush.run(), [AUTHOR]);
    assert.equal(staleAfterPush.writes.length, 0);
  }

  // A second reviewer's valid withdrawal must not clear the PR when the first reviewer's
  // CR(B) only received a stale late APPROVED(A) before pushing C.
  const twoReviewerStale = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(),
    commitsByPr: { 1: linearCommits },
    reviews: [
      ...staleApprovalReviews,
      review('CHANGES_REQUESTED', { id: 12, user: { login: 'other' }, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:10:00Z' }),
      review('APPROVED', { id: 13, user: { login: 'other' }, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:10:00Z' }),
    ] });
  assert.deepEqual(await twoReviewerStale.run(), [AUTHOR]);
  assert.equal(twoReviewerStale.writes.length, 0);

  // An approval on a proven descendant commit B after CR(A) still withdraws once C is pushed.
  const newerCommitWithdrawal = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(),
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
    ] });
  assert.deepEqual(await newerCommitWithdrawal.run(), [MAINTAINER]);

  // Sibling commits A and B merged into C do NOT make B a descendant of A;
  // APPROVED(B) must not withdraw CR(A) even though B follows A in the commit list.
  const mergeDiamondCommits = [
    { sha: COMMIT_A, parents: [{ sha: COMMIT_BASE }] },
    { sha: COMMIT_B, parents: [{ sha: COMMIT_BASE }] },
    { sha: HEAD, parents: [{ sha: COMMIT_A }, { sha: COMMIT_B }] },
  ];
  const siblingBranchApproval = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(),
    commitsByPr: { 1: mergeDiamondCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
    ] });
  assert.deepEqual(await siblingBranchApproval.run(), [AUTHOR]);
  assert.equal(siblingBranchApproval.writes.length, 0);

  // Dismissing a sibling or force-pushed non-HEAD review must not erase CR(A),
  // whereas dismissing a review on a proven descendant commit B still supersedes CR(A).
  for (const commits of [mergeDiamondCommits, [{ sha: HEAD, parents: [{ sha: COMMIT_BASE }] }]]) {
    const dismissedSibling = fixture({ eventName: 'workflow_run', action: 'synchronize',
      labels: [REVIEWABLE], timeline: [labelEvent(REVIEWABLE, '01:00')],
      commitsByPr: { 1: commits },
      reviews: [
        review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
        review('DISMISSED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
      ] });
    assert.deepEqual(await dismissedSibling.run(), [AUTHOR]);
  }
  const dismissedDescendant = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [REVIEWABLE], timeline: [labelEvent(REVIEWABLE, '01:00')],
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
      review('DISMISSED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
    ] });
  assert.deepEqual(await dismissedDescendant.run(), [REVIEWABLE]);
  assert.equal(dismissedDescendant.writes.length, 0);

  // Symmetric check: a late CHANGES_REQUESTED on ancestor commit A cannot override
  // an APPROVED on descendant commit B after pushing commit C.
  const lateCrOverApproval = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '01:00')],
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('APPROVED', { id: 10, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 11, commit_id: COMMIT_A, submitted_at: '2026-11-28T03:00:00Z' }),
    ] });
  assert.deepEqual(await lateCrOverApproval.run(), [MAINTAINER]);
  assert.equal(lateCrOverApproval.writes.length, 0);

  // Post-write recheck catches a racing approval on the original old-head request commit
  // submitted just before addLabels(AUTHOR), while rejecting a stale earlier-commit approval.
  let injected = false;
  const racingOldHeadApproval = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '01:00')],
    reviews: [review('CHANGES_REQUESTED', { id: 10, commit_id: OLD, submitted_at: '2026-11-28T02:00:00Z' })],
    onAdd(_pr, { reviews }) {
      if (!injected) {
        injected = true;
        reviews.push(review('APPROVED', { id: 11, commit_id: OLD, submitted_at: '2026-11-28T05:59:59Z' }));
      }
    } });
  assert.deepEqual(await racingOldHeadApproval.run(), [MAINTAINER]);

  let staleInjected = false;
  const racingStaleEarlierApproval = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [MAINTAINER], timeline: [labelEvent(MAINTAINER, '01:00')],
    commitsByPr: { 1: linearCommits },
    reviews: [review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:00:00Z' })],
    onAdd(_pr, { reviews }) {
      if (!staleInjected) {
        staleInjected = true;
        reviews.push(review('APPROVED', { id: 11, commit_id: COMMIT_A, submitted_at: '2026-11-28T05:59:59Z' }));
      }
    } });
  assert.deepEqual(await racingStaleEarlierApproval.run(), [AUTHOR]);

  // Post-write recheck after AUTHOR -> MAINTAINER catches a racing old-head
  // CHANGES_REQUESTED from another maintainer, while rejecting a stale ancestor CR
  // and keeping head-bound READY -> MAINTAINER scoped to the current head.
  let racingOldCrInjected = false;
  const racingOldHeadCrOnMaintainer = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(),
    reviews: withdrawnBeforePush,
    onAdd(_pr, { reviews }) {
      if (!racingOldCrInjected) {
        racingOldCrInjected = true;
        reviews.push(review('CHANGES_REQUESTED', {
          id: 12, user: { login: 'other' }, commit_id: OLD, submitted_at: '2026-11-28T05:59:59Z',
        }));
      }
    } });
  assert.deepEqual(await racingOldHeadCrOnMaintainer.run(), [AUTHOR]);
  assert.equal(racingOldCrInjected, true);

  let staleOldCrInjected = false;
  const racingStaleAncestorCrOnMaintainer = fixture({ eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: automatedTimeline(),
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
      review('APPROVED', { id: 12, user: { login: 'other' }, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:05:00Z' }),
    ],
    onAdd(_pr, { reviews }) {
      if (!staleOldCrInjected) {
        staleOldCrInjected = true;
        reviews.push(review('CHANGES_REQUESTED', {
          id: 13, user: { login: 'other' }, commit_id: COMMIT_A, submitted_at: '2026-11-28T05:59:59Z',
        }));
      }
    } });
  assert.deepEqual(await racingStaleAncestorCrOnMaintainer.run(), [MAINTAINER]);
  assert.equal(staleOldCrInjected, true);

  let headBoundCrInjected = false;
  const racingOldCrOnReadyRevocation = fixture({
    eventName: 'schedule', payload: { schedule: '17 */4 * * *' },
    labels: [READY],
    timeline: [labelEvent(READY, '01:00', { id: 1 })],
    comments: [{
      id: 99, user: { login: 'github-actions[bot]' },
      body: `<!-- pr-status-label:ready-to-merge sha=${HEAD} label=1 -->`,
    }],
    merge: { mergeStateStatus: 'DIRTY' },
    onAdd(_pr, { reviews }) {
      if (!headBoundCrInjected) {
        headBoundCrInjected = true;
        reviews.push(review('CHANGES_REQUESTED', {
          id: 12, user: { login: 'other' }, commit_id: OLD, submitted_at: '2026-11-28T05:59:59Z',
        }));
      }
    },
  });
  assert.deepEqual(await racingOldCrOnReadyRevocation.run(), [MAINTAINER]);
  assert.equal(headBoundCrInjected, true);

  // Multi-review sequence between scans: CR1 -> APPROVED -> CR2 -> DISMISSED(CR2)
  // still clears automated awaiting-author (both on HEAD and after a push).
  const dismissedSecondRequestTimeline = () => [
    ...automatedTimeline(),
    { id: 20, event: 'review_dismissed', created_at: '2026-11-28T04:00:00Z',
      dismissed_review: { review_id: 12, state: 'changes_requested' } },
  ];
  for (const [eventName, action, commitId] of [
    ['schedule', undefined, HEAD],
    ['workflow_run', 'synchronize', OLD],
  ]) {
    const multiStepCleared = fixture({
      eventName, action, payload: eventName === 'schedule' ? { schedule: '7 * * * *' } : undefined,
      labels: [AUTHOR], timeline: dismissedSecondRequestTimeline(),
      reviews: [
        review('CHANGES_REQUESTED', { id: 10, commit_id: commitId, submitted_at: '2026-11-28T02:00:00Z' }),
        review('APPROVED', { id: 11, commit_id: commitId, submitted_at: '2026-11-28T03:00:00Z' }),
        review('DISMISSED', { id: 12, commit_id: commitId, submitted_at: '2026-11-28T03:30:00Z' }),
      ],
    });
    assert.deepEqual(await multiStepCleared.run(), [MAINTAINER]);
  }

  // If the follow-up CR2 after APPROVED is still active, awaiting-author remains.
  const multiStepActiveCr2 = fixture({
    eventName: 'schedule', payload: { schedule: '7 * * * *' },
    labels: [AUTHOR], timeline: automatedTimeline(),
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: HEAD, submitted_at: '2026-11-28T02:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: HEAD, submitted_at: '2026-11-28T03:00:00Z' }),
      review('CHANGES_REQUESTED', { id: 12, commit_id: HEAD, submitted_at: '2026-11-28T03:30:00Z' }),
    ],
  });
  assert.deepEqual(await multiStepActiveCr2.run(), [AUTHOR]);
  assert.equal(multiStepActiveCr2.writes.length, 0);

  // Stale earlier-commit or sibling approvals still cannot withdraw CR1 even if
  // a later CR2 is submitted and dismissed.
  const staleBeforeDismissedCr2 = fixture({
    eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: dismissedSecondRequestTimeline(),
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_B, submitted_at: '2026-11-28T02:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_A, submitted_at: '2026-11-28T03:00:00Z' }),
      review('DISMISSED', { id: 12, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:30:00Z' }),
    ],
  });
  assert.deepEqual(await staleBeforeDismissedCr2.run(), [AUTHOR]);
  assert.equal(staleBeforeDismissedCr2.writes.length, 0);

  const staleAfterDismissedCr2 = fixture({
    eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: dismissedSecondRequestTimeline(),
    commitsByPr: { 1: linearCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
      review('DISMISSED', { id: 12, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_A, submitted_at: '2026-11-28T03:30:00Z' }),
    ],
  });
  assert.deepEqual(await staleAfterDismissedCr2.run(), [AUTHOR]);
  assert.equal(staleAfterDismissedCr2.writes.length, 0);

  const siblingAfterDismissedCr2 = fixture({
    eventName: 'workflow_run', action: 'synchronize',
    labels: [AUTHOR], timeline: dismissedSecondRequestTimeline(),
    commitsByPr: { 1: mergeDiamondCommits },
    reviews: [
      review('CHANGES_REQUESTED', { id: 10, commit_id: COMMIT_A, submitted_at: '2026-11-28T02:00:00Z' }),
      review('DISMISSED', { id: 12, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:00:00Z' }),
      review('APPROVED', { id: 11, commit_id: COMMIT_B, submitted_at: '2026-11-28T03:30:00Z' }),
    ],
  });
  assert.deepEqual(await siblingAfterDismissedCr2.run(), [AUTHOR]);
  assert.equal(siblingAfterDismissedCr2.writes.length, 0);
});

test('hourly recent-activity sweep reconciles reviews and thread replies while keeping blocked and unlabeled guards', async () => {
  const recentPayload = { schedule: '7 * * * *' };
  // Copilot/outside COMMENTED review moves ready-for-review to awaiting-maintainer.
  const copilotReview = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [REVIEWABLE], permission: 'none',
    reviews: [review('COMMENTED', { user: { login: 'copilot-pull-request-reviewer[bot]' } })] });
  assert.deepEqual(await copilotReview.run(), [MAINTAINER]);

  // Maintainer CHANGES_REQUESTED moves review-in-progress to awaiting-author.
  const changesRequested = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [PROGRESS], reviews: [review('CHANGES_REQUESTED')] });
  assert.deepEqual(await changesRequested.run(), [AUTHOR]);

  // Author review-thread reply moves awaiting-author to awaiting-maintainer.
  const threadReply = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [AUTHOR], reviews: [review('CHANGES_REQUESTED')], threadReplies: [
      { id: 123, user: { login: 'reviewer' }, pull_request_review_id: 10, body: 'Fix this.' },
      { id: 124, user: { login: 'author' }, body: 'Fixed.', in_reply_to_id: 123,
        created_at: '2026-11-28T04:00:00Z' },
    ] });
  assert.deepEqual(await threadReply.run(), [MAINTAINER]);

  // Review dismissal withdraws an automated awaiting-author handoff.
  const dismissed = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [AUTHOR], reviews: [review('DISMISSED')], timeline: [
      labelEvent(AUTHOR, '03:00', { actor: { login: 'github-actions[bot]' } }),
      { id: 2, event: 'review_dismissed', created_at: '2026-11-28T04:00:00Z',
        dismissed_review: { review_id: 10, state: 'changes_requested' } },
    ] });
  assert.deepEqual(await dismissed.run(), [MAINTAINER]);

  // Blocked and unlabeled PRs remain untouched on the recent-activity sweep.
  const blocked = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [BLOCKED], reviews: [review('COMMENTED')] });
  assert.deepEqual(await blocked.run(), [BLOCKED]);
  assert.equal(blocked.writes.length, 0);

  const unlabeled = fixture({ eventName: 'schedule', payload: recentPayload,
    labels: [], reviews: [review('COMMENTED')] });
  assert.deepEqual(await unlabeled.run(), []);
  assert.equal(unlabeled.writes.length, 0);

  // Ready/cleanup sweep still skips active non-ready PRs.
  const readySweep = fixture({ eventName: 'schedule', payload: { schedule: '17 */4 * * *' },
    labels: [PROGRESS], reviews: [review('COMMENTED')] });
  assert.deepEqual(await readySweep.run(), [PROGRESS]);
  assert.equal(readySweep.writes.length, 0);
});

test('workflow definitions exclude fork review triggers and match scheduled sweep crons', () => {
  const activityWorkflow = readFileSync(join(__dirname, '../workflows/pr-review-signal.yml'), 'utf8');
  assert.doesNotMatch(activityWorkflow, /\bpull_request_review(?:_comment)?:/);
  const statusWorkflow = readFileSync(join(__dirname, '../workflows/pr-status-label.yml'), 'utf8');
  assert.match(statusWorkflow, /cron:\s*'7 \* \* \* \*'/);
  assert.match(statusWorkflow, /cron:\s*'17 \*\/4 \* \* \*'/);
  assert.match(statusWorkflow, /github\.event\.workflow_run\.event == 'pull_request'/);
  assert.doesNotMatch(statusWorkflow, /pull_request_review(?:_comment)?/);
});
