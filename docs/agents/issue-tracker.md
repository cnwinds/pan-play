# Issue tracker: GitHub

Issue 和 PRD 都记在 GitHub Issues（`cnwinds/pan-play`），用 `gh` 操作。

- 新建：`gh issue create --title "..." --body "..."`
- 查看：`gh issue view <number> --comments`
- 列出：`gh issue list --state open --json number,title,body,labels,comments`
- 评论：`gh issue comment <number> --body "..."`
- 标签：`gh issue edit <number> --add-label "..."` / `--remove-label "..."`
- 关闭：`gh issue close <number> --comment "..."`

技能里说 "publish to the issue tracker" 就是新建 issue，"fetch the relevant ticket" 就是 `gh issue view <number> --comments`。

**PRs as a request surface: no.**（`/triage` 会读这一行。）

## Wayfinding operations

`/wayfinder` 用。map 是一个 issue，ticket 是它的子 issue。

- **Map**：带 `wayfinder:map` 标签的 issue，正文是 Notes / Decisions-so-far / Fog。
- **Child ticket**：用 `gh api` 挂成 map 的 sub-issue，标签 `wayfinder:<research|prototype|grilling|task>`。用不了 sub-issue 时，写进 map 的任务列表，并在子 issue 开头写 `Part of #<map>`。
- **Blocking**：用 GitHub 的 issue dependencies：`gh api --method POST repos/<owner>/<repo>/issues/<child>/dependencies/blocked_by -F issue_id=<阻塞者的数据库 id>`，id 用 `gh api repos/<owner>/<repo>/issues/<n> --jq .id` 取，不是 `#number`。用不了时在正文开头写 `Blocked by: #<n>`。
- **Frontier query**：map 下打开的子 issue，去掉还有打开的阻塞者的和已有负责人的，按 map 里的顺序取第一个。
- **Claim**：`gh issue edit <n> --add-assignee @me`，开工前先做这一步。
- **Resolve**：评论写结论，关闭 issue，再把要点和链接补进 map 的 Decisions-so-far。
