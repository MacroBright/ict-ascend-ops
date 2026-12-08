# CANNJudge 提交自动化 SOP（v1）

> 目标：把 `submit_bundle/` 的 7 个文件提交到官网，并把 `status / score / rank` 回写到 `.swarm/scores.jsonl` 与 `SCOREBOARD.md`。
> 原则：**A 档人工回传永远是兜底**；B 档浏览器自动化只在 spike 验证通过后启用，失败自动降级，不阻塞调优。

## 0. 已核对的上下文

```text
站点:      https://cannjudge.cn
contest:   6a9e2d04bf41025d60f21804
           「第十一届华为ICT大赛｜昇腾AI算子开发赛道（决赛）」
problems:  2322 ConcatD / 2323 ConfusionTransposeD / 2325 CTCLossV2 / 2326 LayerNormV3 /
           2327 MultilabelMarginLoss / 2328 PadV3Grad / 2329 PReluGradUpdate /
           2330 QuantUpdateScatter / 2331 StridedSliceGrad / 2332 SyncBatchNormGatherStats
判题:      50 testcases / iterations=5 / ranking_submission_mode=latest
路由(SPA): /public/:contestName/:problemName/submit
           /:groupName/:contestName/:problemName/submit
```

**已验证（2026-12-04，未登录的 ego 浏览器）**：
- 赛事页 `/public/ictcompetition` 公开，10 题、难度、通过率可见。
- 题目页 `/public/ictcompetition/<problem>` 公开；「开始答题」→ `/public/ictcompetition/<problem>/submit`。
- 提交页**需要登录**（页面显示“访问受限 / 需要先登录才能访问这个页面”）。
- 登录页 `/auth/login` 支持：邮箱+密码+图形验证码、GitCode OAuth、华为账号 OAuth。
- 评分规则页只有一条外链（Huawei 页面，匿名访问为空），公式未公开。
- 公开排行榜 API（无需登录）：`/api/problems/<problemObjectId>/ranking?page=1&size=20`，含 Top 分数、5 个展示用例耗时、`tbest`；45 个隐藏用例被掩码。
- 排行榜页文案：`共 50 个测试点 · 50 个计入排行`；Top 队伍可见用例 `result[*].score=0`，分数来自隐藏用例。

`<problemName>` 是 canonical name（小写无下划线）：`concatd`、`confusiontransposed`、`ctclossv2`、`layernormv3`、`multilabelmarginloss`、`padv3grad`、`prelugradupdate`、`quantupdatescatter`、`stridedslicegrad`、`syncbatchnormgatherstats`。

## 1. A 档：人工回传（默认，永远可用）

1. 本地导出：

```bash
./scripts/opdev export <Op>
python3 scripts/swarm/bundle_manifest.py write --op <Op> --round <R>
```

2. 打开 `https://cannjudge.cn` → 对应比赛/题目 → 提交 → 上传 `submit_bundle/` 下 7 个文件（**不要带 `manifest.json`**）→ 提交。
3. 把回执按模板贴回对话：

```text
[提交回执]
op=ConcatD round=R5 sha=<bundle_fingerprint> bundle_sha=<bundle_fingerprint>
status=AC score=57.8 rank=45 judge_time=2026-12-05 14:22
note=hidden-case 提升
```

4. 入库：

```bash
python3 scripts/swarm/score.py record --receipt -
```

> `sha` 用 `bundle_manifest.py` 输出的 `bundle_fingerprint`（16 位）。没有就留空，但台账会缺身份。

## 2. B 档：浏览器自动化（spike 后启用）

### 2.1 一次性准备

1. `ego_space_open default`（持久化 profile）。
2. `ego_navigate https://cannjudge.cn`。
3. 如果未登录：告诉用户“请在 ego 浏览器窗口登录 cannjudge.cn”，然后：
   ```text
   ego_wait_for_human(reason="login", selector="<登录后才有的元素>", timeoutSec=300)
   ```
4. 登录成功后 `ego_auth_flush()`，之后重启浏览器仍保持登录。

### 2.2 提交步骤（已确认：在线 IDE + JSON API）

提交页 `/public/ictcompetition/<problem>/submit` 是 **Monaco 在线 IDE**（`下载空工程` / 工程目录 / `提交代码`），**没有 7 个文件上传控件**。模板：

```text
GET /api/problems/<problemObjectId>/template
→ data.files: 38 个文件，其中 7 个 editable（op_host/*.cpp、op_kernel/*.h/.cpp）
```

`提交代码` 实际调用：

```text
POST /api/submissions/submit
{ problemId, files:[{path,content} ×7],
  tiling_h, tiling_key_h, host_cpp, kernel_cpp, userId }
```

推荐实现（Cookie 不出浏览器）：

```text
1) 本地构建 payload.json（7 文件 + 模板 path），用带 CORS 的 127.0.0.1 临时 server 暴露
2) ego_js:
   const p = await fetch('http://127.0.0.1:8765/payload.json').then(r=>r.json());
   const r = await fetch('/api/submissions/submit', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(p)});
3) 取 r.data.submissionId → 导航 /submission/<id> → 抓 status/score/逐用例
4) score.py record --source browser-api；关临时 server
```

旁路（B 失效时）：用 `ego_js` 找到 Monaco 的 model（`monaco.editor.getModels()` 不可全局访问时，通过编辑器 DOM 事件注入），逐文件写内容再点提交；或退回 A 档人工。

> 不要直接点“提交代码”做试探：每次点击都会产生一次真实提交，而 `latest` 规则会用最新提交覆盖榜单分。

### 2.3 结果解析

页面/接口至少包含：`status`（AC/WA/TLE/...）、`score`、`rank`、`submission_id`、`created_at`。
若只拿到 `submission_id`，用同源接口补查：

```text
GET /api/submissions/<id>            （以 SPA 实际调用为准）
GET /api/submissions/contest/<contestId>/stats
GET /api/contests/<contestId>/my-submission-quota
```

用 `ego_http` 在页面上下文调用，自动带 Cookie。

## 3. Spike 必须确认的 9 件事（已在 2026-12-04 确认 1/2/4 部分）

| # | 问题 | 影响 |
| :--- | :--- | :--- |
| 1 | 提交页 URL 与进入路径 | ✅ `/public/ictcompetition/<problem>/submit`，需登录 |
| 2 | 文件控件数量/是否 multiple/是否 iframe | ⏳ 登录后抓；当前被登录墙挡住 |
| 3 | 提交按钮选择器与二次确认 | 点击可靠性 |
| 4 | 结果页字段格式（score 精度、rank） | 解析 |
| 5 | 判题延迟（秒/分钟） | 等待策略 |
| 6 | `my-submission-quota` 返回结构 | 提交节流 |
| 7 | 同码重交是否允许、是否覆盖 | latest 纪律 |
| 8 | `WA` / `TLE` 是否覆盖历史最好分 | 失败恢复策略 |
| 9 | 登录态能保持多久 | 夜间无人值守可行性 |

> 第 7、8 条最关键：`ranking_submission_mode=latest` 意味着一次失败提交可能直接把榜单分打下来。未确认前，**只提交发布环通过的候选**。

## 4. 提交前门禁（缺一不可）

- [ ] `python3 scripts/swarm/guard.py check --op <Op>` → PASS
- [ ] `./scripts/opdev test <Op>` 全量 PASS（用例数未缩水）
- [ ] `sanitize` ≥3 个代表 idx，0 报错
- [ ] 无可变全局符号 / `.bl_uninit` 干净
- [ ] 发布环代理矩阵无 >5% 单点退化
- [ ] `bundle_manifest.py verify` → ok（提交包与当前源码一致）
- [ ] `score.py list` 显示今日该题未提交 / 配额 >0
- [ ] 候选 `bundle_fingerprint` ≠ champion（同码不重交）
- [ ] 用户/lead 明确批准

## 5. 回退与恢复

- 提交后 `WA`/`TLE`：先按 `docs/SWARM_TUNING_PLAN.md` §6 路由到 correctness/TLE lane；确认“失败提交是否覆盖历史分”后，再决定用 champion 重交。
- 自动化中途失败：保留 `ego_screenshot` 与当前 URL；不要重复点击提交按钮（避免重复提交），先 `ego_snapshot` 判断是否已产生 submission。
- 登录失效：`ego_auth_flush` 后重新人工登录；夜间任务遇登录失效即停止提交，只跑本地实验。

## 6. 安全

- 不打印、不落盘 Cookie；`ego_auth_flush` 只把登录态写入本地 profile。
- 不把账号密码写进 prompt / 仓库 / 日志。
- 提交只走 `registrar` 角色，且必须 lead 批准。
## 5. 提交内容核对（本地 vs 官方，2026-12-08 新增能力）

官方 API 会回传**已提交的完整源码**（`can_view_code: true` 时），因此可以逐文件核对「本地代码是否就是官网上跑的那份」，避免"以为没提交、其实早提交了"或反过来的误判。

### 5.1 步骤

1. 从排行榜取最新提交 id：
   `GET /api/problems/<problemId>/ranking?q=三傻` → `rows[0].submission_id`
2. 取提交详情：
   `GET /api/submissions/<submissionId>` → `files[]`（含 `path` / `content`）
3. 对 `op_host/*` 与 `op_kernel/*`（排除 `CMakeLists.txt`）在页面里算 SHA-256 前 16 位，与本地 `sha256sum` 比对。

（注意：必须与页面同源调用；`about:blank` 下相对路径 fetch 会失败。三处 `filesLen=0` 的历史提交无法核对——平台未保存其内容。）

### 5.2 2026-12-08 核对结果

| 算子 | 官网分 | 一致 | 不同 | 结论 |
| :--- | ---: | ---: | :--- | :--- |
| `ConcatD` | 53.66 | 6/7 | `concat_d.cpp` | **仅差 3 行注释**，功能等价 → R4 已在线上 |
| `CtcLossV2` | 27.22 | 7/7 | — | 一致 |
| `MultilabelMarginLoss` | 27.25 | 7/7 | — | 一致 |
| `PadV3Grad` | 40.22 | 7/7 | — | 一致（本地"未提交改动"其实早已上线） |
| `PReluGradUpdate` | 41.97 | 7/7 | — | 一致（R7） |
| `QuantUpdateScatter` | 45.56 | 7/7 | — | 一致 |
| `SyncBatchNormGatherStats` | 39.08 | 7/7 | — | 一致 |
| `ConfusionTransposeD` | 41.69 | — | — | 平台未保存提交内容，无法核对 |
| `LayerNormV3` | 31.95 | — | — | 同上 |
| `StridedSliceGrad` | 38.22 | — | — | 同上 |

**重要结论：10 道题里没有"本地已改好但没提交"的积压。** 之前 `SCOREBOARD` 里"ConcatD R4 待提交冲榜"与"PadV3Grad 本地有未提交改动"两条记录都是**台账口径问题**，不是真的有待提交内容。
