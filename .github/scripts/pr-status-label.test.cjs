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

const HEAD = 'b'.repeat(40);
const OLD = 'a'.repeat(40);
const READY = 'status/ready-to-merge';
const REVIEWABLE = 'status/ready-for-review';
const MAINTAINER = 'status/awaiting-maintainer';
const AUTHOR = 'status/awaiting-author';
const PROGRESS = 'status/review-in-progress';
const BLOCKED = 'status/blocked';
const marker = sha => `<!-- pr-status-label:ready-to-merge sha=${sha} -->`;
const review = (state, overrides = {}) => ({ id: 10, state, commit_id: HEAD,
  user: { login: 'reviewer' }, submitted_at: '2026-11-28T02:00:00Z', ...overrides });

function fixture(options = {}) {
  const pr = { number: 1, state: options.state || 'open', draft: options.draft || false,
    head: { sha: HEAD }, user: { login: 'author' },
    labels: (options.labels || []).map(name => ({ name })) };
  const comments = structuredClone(options.comments || []);
  const writes = [];
  let reads = 0;
  let checkPages = 0;
  const context = { repo: { owner: 'apache', repo: 'brpc' },
    eventName: options.eventName || 'pull_request_target',
    payload: { action: options.action || 'opened', pull_request: {
      number: 1, head: { sha: options.eventHead || HEAD },
      updated_at: options.eventAt || options.timeline?.filter(item => item.event === 'labeled'
        && item.label?.name === options.eventLabel).at(-1)?.created_at || '2026-11-28T01:00:00Z' },
      label: { name: options.eventLabel },
      sender: { login: 'labeler' },
      repository: { default_branch: 'master' }, ...options.payload } };
  const issues = {
    listComments() {}, listEventsForTimeline() {},
    async removeLabel({ name }) {
      writes.push(['remove', name]);
      pr.labels = pr.labels.filter(label => label.name !== name);
    },
    async addLabels({ labels }) {
      writes.push(['add', ...labels]);
      for (const name of labels) pr.labels.push({ name });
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
  const pulls = { list() {}, listReviews() {}, listReviewComments() {}, async get() {
    options.onRead?.(pr, ++reads);
    return { data: structuredClone(pr) };
  } };
  const repos = { listPullRequestsAssociatedWithCommit() {}, getBranchRules() {},
    async getCollaboratorPermissionLevel() {
      if (options.permissionError) throw Object.assign(new Error('Permission lookup failed'),
        { status: options.permissionError });
      return { data: { permission: options.permission || 'write' } };
    } };
  const github = {
    rest: { pulls, issues, repos },
    async paginate(method) {
      if (method === issues.listComments) return structuredClone(comments);
      if (method === issues.listEventsForTimeline) return options.timeline || (options.labels || [])
        .filter(name => name.startsWith('status/')).map((name, i) => ({
          id: i + 1, event: 'labeled', label: { name }, actor: { login: name === AUTHOR ? 'github-actions[bot]' : 'labeler' },
          created_at: name === AUTHOR ? '2026-11-28T02:30:00Z' : '2026-11-28T01:00:00Z',
        }));
      if (method === pulls.listReviewComments) return options.threadReplies || [];
      if (method === repos.getBranchRules) return options.rules || [];
      if (method === repos.listPullRequestsAssociatedWithCommit) return options.associatedPrs || [];
      if (method === pulls.listReviews) return structuredClone(options.reviews || []);
      if (method === pulls.list) return options.openPrs || [];
      throw new Error('Unexpected API pagination');
    },
    async graphql() { return { repository: { pullRequest: { headRefOid: HEAD,
      reviewDecision: null, mergeStateStatus: 'CLEAN', ...options.merge,
      commits: { nodes: [{ commit: { statusCheckRollup: { contexts:
        options.checkPages?.[checkPages++] || { nodes: options.checks || [],
          pageInfo: { hasNextPage: false } } } } }] },
    } } }; },
  };
  return { pr, github, context, comments, writes,
    async run() {
      await sync({ github, context, core: { info() {} }, number: 1, now: options.now });
      return pr.labels.map(label => label.name).sort();
    } };
}

function signalOptions(reviews, extra = {}) {
  return { labels: [PROGRESS], reviews, eventName: 'workflow_run',
    payload: { workflow_run: { name: 'PR review signal',
      event: 'pull_request_review', head_sha: HEAD,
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
  const f = fixture({ labels: [READY], action: 'synchronize', eventHead: OLD });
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

test('routine scans preserve an explicit handoff even when old reviews exist', async () => {
  const f = fixture({ labels: [PROGRESS], reviews: [review('COMMENTED')], eventName: 'schedule',
    timeline: [{ id: 1, event: 'labeled', label: { name: PROGRESS },
      created_at: '2026-11-28T03:00:00Z' }] });
  assert.deepEqual(await f.run(), [PROGRESS]);
  assert.equal(f.writes.length, 0);
});

test('batch repairs a missing state from current reviews and preserves blockers', async () => {
  assert.deepEqual(await fixture({ eventName: 'schedule', reviews: [review('COMMENTED')] }).run(),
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
    workflow_run: { name: 'PR review signal', event: 'pull_request_review', head_sha: HEAD,
      display_title: 'PR review signal #999 review #10',
      pull_requests: [{ number: 1, base: { repo: { full_name: 'apache/brpc' } } }] } } });
  assert.deepEqual(await collect(f), [1]);
  f.context.payload.workflow_run.event = 'push';
  assert.deepEqual(await collect(f), []);
  f.context.payload.workflow_run.event = 'pull_request_review_comment';
  f.context.payload.workflow_run.pull_requests = [];
  assert.deepEqual(await collect(f), []); // A forged title cannot fill a missing association.
  const fallback = fixture({ eventName: 'workflow_run', associatedPrs: [
    { number: 2, base: { repo: { full_name: 'apache/brpc' } } },
    { number: 3, base: { repo: { full_name: 'other/brpc' } } },
  ], payload: { pull_request: undefined, workflow_run: {
    name: 'PR review signal', event: 'pull_request_review', head_sha: HEAD } } });
  assert.deepEqual(await collect(fallback), [2]);
  f.context.payload.repository.id = 123;
  f.context.payload.workflow_run.pull_requests = [
    { number: 4, base: { repo: { id: 123 } } },
    { number: 5, base: { repo: { id: 456 } } },
    { number: 6 },
  ];
  assert.deepEqual(await collect(f), [4]);
});

test('manual scan validates an explicit PR number and scans all small backlogs', async () => {
  const f = fixture({ eventName: 'workflow_dispatch', openPrs: [{ number: 3 }, { number: 1 }],
    payload: { pull_request: undefined } });
  assert.deepEqual(await collect(f), [1, 3]);
  f.context.payload.inputs = { pr_number: '12' };
  assert.deepEqual(await collect(f), [12]);
  f.context.payload.inputs.pr_number = '-1';
  await assert.rejects(collect(f), /positive integer/);
});

test('batch skips idle unenrolled PRs but retains active and enrolled work', async () => {
  const now = Date.parse('2026-11-29T00:00:00Z');
  const ago = days => new Date(now - days * 86400000).toISOString();
  for (const eventName of ['schedule', 'workflow_dispatch']) {
    const f = fixture({ eventName, payload: { pull_request: undefined }, openPrs: [
      { number: 1, updated_at: ago(91), labels: [] },
      { number: 2, updated_at: ago(90), labels: [] },
      { number: 3, updated_at: ago(1), labels: [], created_at: ago(365) },
      { number: 4, updated_at: ago(365), labels: [{ name: AUTHOR }] },
      { number: 5, updated_at: ago(365), labels: [{ name: 'area/http' }] },
    ] });
    assert.deepEqual(await collect({ ...f, now }), [2, 3, 4]);
    assert.deepEqual(await collect({ ...f, now, idleDays: '30' }), [3, 4]);
    f.context.payload.inputs = { pr_number: '1' };
    assert.deepEqual(await collect({ ...f, now }), [1]);
  }
});

test('batch rejects invalid idle thresholds; PR events bypass the age filter', async () => {
  const f = fixture({ eventName: 'schedule', payload: { pull_request: undefined } });
  for (const idleDays of [0, -1, 1.5, 'invalid', '']) {
    await assert.rejects(collect({ ...f, idleDays }), /positive integer/);
  }
  const event = fixture({ payload: { pull_request: { number: 1,
    updated_at: '2020-01-01T00:00:00Z' } } });
  assert.deepEqual(await collect(event), [1]);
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
      payload: { workflow_run: { name: 'PR review signal',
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
  for (const eventName of ['issue_comment', 'schedule']) {
    const f = fixture({ eventName, labels: [AUTHOR], comments: [reply],
      payload: { comment: reply }, reviews: [review('CHANGES_REQUESTED'),
        review('APPROVED', { id: 11, user: { login: 'other' },
          submitted_at: '2026-11-28T05:00:00Z' })] });
    assert.deepEqual(await f.run(), [AUTHOR]);
  }
});

test('a fresh review-thread reply asks for verification and an old one does not', async () => {
  for (const [at, expected] of [['01:00', AUTHOR], ['04:00', MAINTAINER]]) {
    const f = fixture({ eventName: 'schedule', labels: [AUTHOR],
      reviews: [review('CHANGES_REQUESTED')], threadReplies: [
        { user: { login: 'author' }, body: 'Addressed here.', in_reply_to_id: 123,
          created_at: `2026-11-28T${at}:00Z` },
      ] });
    assert.deepEqual(await f.run(), [expected]);
  }
});

test('scheduled reconciliation recovers a missed completion without resetting a newer review', async () => {
  const f = fixture({ eventName: 'schedule', labels: [PROGRESS], reviews: [review('COMMENTED')] });
  assert.deepEqual(await f.run(), [MAINTAINER]);
  const newer = fixture({ eventName: 'schedule', labels: [PROGRESS],
    reviews: [review('COMMENTED')], timeline: [labelEvent(PROGRESS, '03:00')] });
  assert.deepEqual(await newer.run(), [PROGRESS]);
});

test('readiness records survive either order of a maintainer label swap', async () => {
  const f = fixture({ labels: [READY], action: 'unlabeled', eventLabel: MAINTAINER,
    now: Date.parse('2026-11-28T04:01:00Z'), timeline: [labelEvent(READY, '04:00')] });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.writes.length, 0); // The exact-head recording job is still pending.
  f.context.payload.action = 'labeled';
  f.context.payload.label.name = READY;
  f.context.payload.pull_request.updated_at = '2026-11-28T04:00:00Z';
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.comments[0].body, marker(HEAD));

  const swapped = fixture({ labels: [MAINTAINER, READY], action: 'labeled', eventLabel: READY });
  await swapped.run();
  assert.ok(swapped.comments.some(comment => comment.body === marker(HEAD)));
  swapped.pr.labels = [{ name: READY }];
  swapped.context.payload.action = 'unlabeled';
  swapped.context.payload.label.name = MAINTAINER;
  assert.deepEqual(await swapped.run(), [READY]);
});

test('missing readiness confirmation expires and a push cannot borrow the grace period', async () => {
  for (const [action, now] of [
    ['opened', '2026-11-28T04:11:00Z'], ['synchronize', '2026-11-28T04:01:00Z'],
  ]) {
    const f = fixture({ labels: [READY], action, now: Date.parse(now),
      timeline: [labelEvent(READY, '04:00')] });
    assert.deepEqual(await f.run(), [MAINTAINER]);
    assert.equal(f.comments.length, 0);
  }
});

test('accepted review head is recorded and only its superseded handoff is requeued', async () => {
  const accepted = fixture({ labels: [PROGRESS], action: 'labeled', eventLabel: PROGRESS });
  assert.deepEqual(await accepted.run(), [PROGRESS]);
  assert.equal(accepted.comments[0].body, progressMarker(HEAD));
  for (const eventName of ['pull_request_target', 'schedule', 'workflow_run']) {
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
  const f = fixture({ labels: [AUTHOR], eventName: 'schedule', reviews: [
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

test('BEHIND blocks readiness only when legacy protection or rulesets require an up-to-date branch', async () => {
  for (const [protection, rules, expected] of [
    [true, [], MAINTAINER],
    [false, [{ type: 'required_status_checks', parameters: {
      strict_required_status_checks_policy: true } }], MAINTAINER],
    [false, [], READY],
  ]) {
    const f = fixture({ labels: [READY], comments: [botRecord(marker(HEAD))],
      merge: { mergeStateStatus: 'BEHIND', baseRef: { name: 'master',
        branchProtectionRule: { requiresStrictStatusChecks: protection } } }, rules });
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
    permission: 'triage' });
  assert.deepEqual(await f.run(), [READY]);
  assert.equal(f.writes.length, 0);
});
