[English version](CONTRIBUTING.md)

如果你遇到问题或需要新功能，欢迎[创建issue](https://github.com/apache/brpc/issues/new/choose)。

如果你可以解决某个[issue](https://github.com/apache/brpc/issues), 欢迎发送PR。

发送PR前请确认：

* 保持 PR 小而聚焦，每个 PR 只做一件事；详见[PR 范围与拆分](#pr-范围与拆分)。
* 你的代码符合[google C++代码规范](https://google.github.io/styleguide/cppguide.html)。缩进最好为4个空格。
* 代码出现的位置和其定位相符。比如对于某特定协议的扩展代码不该出现在server.cpp, channel.cpp这些较为通用的类中，而一些非常通用的改动也不该深藏在某个特定协议的cpp中。
* 有对应的单测代码。

提交PR后请确认：

* [GitHub Actions](https://github.com/apache/brpc/actions)成功通过。

## PR 范围与拆分

每个 PR 应聚焦于单一、明确的目标，便于独立评审、定位问题（bisect）、
cherry-pick 和回滚：

* 将不相关的改动拆分为独立的 PR。不要把生产代码修复或行为变更与 CI、工具链、
  格式化、纯重构或不相关的测试改动混在同一个 PR 中。
* 如果在做 CI、测试或功能开发时发现了潜在的生产代码 bug，请将该 bug 修复
  （连同针对性的单测）拆分为独立的前置 PR，并在后续 PR 中关联引用。
* 同一 PR 内的 commit 也应保持聚焦、逻辑自洽，避免夹带与当前目标无关的顺手清理。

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
