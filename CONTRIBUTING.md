If you meet any problem or request a new feature, you're welcome to [create an issue](https://github.com/apache/brpc/issues/new/choose).

If you can solve any of [the issues](https://github.com/apache/brpc/issues), you're welcome to send the PR to us.

Before the PR:

* Make sure your code style conforms to [google C++ coding style](https://google.github.io/styleguide/cppguide.html). Indentation is preferred to be 4 spaces.
* The code appears where it should be. For example the code to support an extra protocol should not be put in general classes like server.cpp, channel.cpp, while a general modification would better not be hidden inside a very specific protocol.
* Has unittests.

After the PR:

* Make sure the [GitHub Actions](https://github.com/apache/brpc/actions) passed.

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

# Chinese version

如果你遇到问题或需要新功能，欢迎[创建issue](https://github.com/apache/brpc/issues/new/choose)。

如果你可以解决某个[issue](https://github.com/apache/brpc/issues), 欢迎发送PR。

发送PR前请确认：

* 你的代码符合[google C++代码规范](https://google.github.io/styleguide/cppguide.html)。缩进最好为4个空格。
* 代码出现的位置和其定位相符。比如对于某特定协议的扩展代码不该出现在server.cpp, channel.cpp这些较为通用的类中，而一些非常通用的改动也不该深藏在某个特定协议的cpp中。
* 有对应的单测代码。

提交PR后请确认：

* [GitHub Actions](https://github.com/apache/brpc/actions)成功通过。

## 评审工作流标签

每个 PR 最多带一个 `status/*` 标签，用来表示下一步需要谁处理：

* `status/ready-for-review`：等待安排评审。
* `status/review-in-progress`：评审已被人工或 AI 服务接手。
* `status/awaiting-author`：需要作者回应评审意见。
* `status/awaiting-maintainer`：需要 maintainer 判断、验证或批准。
* `status/ready-to-merge`：所需批准与检查均已满足，可以合入。
* `status/blocked`：被外部依赖阻塞，原因写在 PR 中。

草稿、已关闭和已合入的 PR 不带工作流标签。标签表示待办动作，不代表所有权，
任何人都可以评审。AI 意见仅供参考，是否阻塞推进由 maintainer 判断。
普通 GitHub Actions 使用仓库自带 token 同步可观察的生命周期和评审事件，
不要求个人 AI token，也无需逐个 PR 执行 `/triage`。作者回复后仍需验证，
批准也不会自动将 PR 标为可合入。评审可以使用任意服务或本地 agent。
完整的交接规则见
[.github/skills/pr-workflow/SKILL.md](.github/skills/pr-workflow/SKILL.md)。
