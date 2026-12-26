[中文版](CONTRIBUTING_zh.md)

If you meet any problem or request a new feature, you're welcome to [create an issue](https://github.com/apache/brpc/issues/new/choose).

If you can solve any of [the issues](https://github.com/apache/brpc/issues), you're welcome to send the PR to us.

Before the PR:

* Keep the PR small and focused on one purpose; see [Pull request scope](#pull-request-scope).
* Make sure your code style conforms to [google C++ coding style](https://google.github.io/styleguide/cppguide.html). Indentation is preferred to be 4 spaces.
* The code appears where it should be. For example the code to support an extra protocol should not be put in general classes like server.cpp, channel.cpp, while a general modification would better not be hidden inside a very specific protocol.
* Has unittests.

After the PR:

* Make sure the [GitHub Actions](https://github.com/apache/brpc/actions) passed.

## Pull request scope

Keep each pull request focused on a single, well-defined purpose so it is easy
to review, bisect, cherry-pick, and revert independently:

* Split unrelated changes into separate PRs. Do not mix production bugfixes or
  behavior changes with CI, tooling, formatting, pure refactoring, or unrelated
  test changes.
* If working on CI, tests, or a feature uncovers a latent production bug, file
  the bugfix (with its own targeted unit test) as a standalone prerequisite PR
  and reference it from the follow-up PR.
* Keep commits within a PR focused and logically self-contained; avoid
  drive-by cleanups outside the scope of the change.

## Review workflow labels

A pull request is tracked with at most one `status/*` label that records where
it needs attention next:

* `status/ready-for-review`: waiting for a review to be arranged.
* `status/review-in-progress`: a person or an AI service has taken up the review.
* `status/awaiting-author`: the author needs to answer review feedback.
* `status/awaiting-maintainer`: a maintainer needs to decide, verify, or approve.
* `status/ready-to-merge`: required approvals and checks are satisfied; ready to merge.
* `status/blocked`: an external dependency stops progress; the reason is in the PR.

Draft, closed, and merged pull requests carry no workflow label. A label records
the pending action, not ownership, so anyone may still review. AI findings are
advisory; maintainers decide whether feedback blocks progress. Ordinary GitHub
Actions synchronize observable lifecycle and review events using the
repository's built-in token. No personal AI token or per-PR `/triage` command is
required. Author replies request verification, and approvals do not automatically
mark a PR ready to merge.
Reviewers may use any service or local agent; the full handoff rules are in
[.github/skills/pr-workflow/SKILL.md](.github/skills/pr-workflow/SKILL.md).
