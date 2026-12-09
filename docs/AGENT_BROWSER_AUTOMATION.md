# Agent 操控浏览器：云实例开关 + 官网提交/查分（可复用实现）

> 目的：让一个新 agent 在 **30 分钟内**具备两项能力 ——
> ① 用脚本开关云 NPU 实例（不浪费卡时）；② 在官网提交算子包并拿回分数。
> 本文只写**已验证可用**的路径，每条都注明验证日期与证据；未验证的写 `TODO`。
> 配套现成脚本：[`scripts/cannlab_power.sh`](../scripts/cannlab_power.sh)（通道 A）、[`scripts/opdev`](../scripts/opdev)。
> 早期探索版：[`SUBMIT_AUTOMATION.md`](SUBMIT_AUTOMATION.md)（保留历史，其中未验证项请看本文）。

---

## 0. 结论先行：两条通道，不要混

| 通道 | 做什么 | 认证方式 | 需要浏览器工具吗 | 实现难度 |
| :--- | :--- | :--- | :--: | :--: |
| **A** | 云实例 `start / stop / status` | **Cookie**（gitcode 会话） | ❌ 纯 curl/python | 低 |
| **B** | 官网提交、查分、查排名 | **浏览器登录态**（cannjudge 会话） | ✅ 必须 | 中 |

**关键区分**：A 的 cookie 可以**导出成文件**，之后与浏览器无关；B 的会话**不要尝试导出**（走浏览器内 `fetch` 最省事、也最安全）。

---

## 1. 通道 A：云实例开关（纯 HTTP）

### 1.1 原理

CANNLab 的实例控制是 gitcode 的一个 REST 代理，**只认 Cookie**：

```text
GET  https://web-api.gitcode.com/score-proxy/api/v1/shop/third-party/resources/<instance_key>
POST https://web-api.gitcode.com/score-proxy/api/v1/shop/third-party/resources/<instance_key>/start
POST https://web-api.gitcode.com/score-proxy/api/v1/shop/third-party/resources/<instance_key>/stop
```

必须带的头（缺一个就可能 403 / 返回登录页 HTML）：

```http
Cookie: <gitcode 会话 cookie 全量>
User-Agent: Mozilla/5.0 (X11; Linux x86_64) ... Chrome/131.0.0.0 Safari/537.36
Accept: application/json, text/plain, */*
Origin: https://gitcode.com
Referer: https://gitcode.com/?tn=cannlab-environment
```

响应体里真正的字段在 `content`（或 `data`）下：

```json
{ "content": { "instance_name": "...", "status": "RUNNING|SHUTTING_DOWN|SHUTDOWN",
               "status_code": 3, "start_time": "...", "expire_time": "...",
               "used_duration": 1234, "allowed_actions": ["stop"] } }
```

### 1.2 一次性：把 Cookie 导出成文件

用任意能读浏览器 cookie 库的工具。以 DSH 的 ego 浏览器（CDP）为例：

```javascript
// ego 浏览器会话内：CDP 读全量 cookie（含 HttpOnly）
const { cookies } = await cdp('Network.getAllCookies');
const keep = cookies.filter(c => /gitcode\.com$/.test(c.domain) || c.domain.endsWith('.gitcode.com'));
// 落盘到 ~/.swarm_cannlab_cookies.json，权限 600
```

要点：
- **必须用 CDP 的 `Network.getAllCookies`（或 Playwright 的 `context.cookies()`）**——JS 的 `document.cookie` 读不到 `HttpOnly`，会漏关键项。
- 文件权限 `chmod 600`，**不要进 git**（本仓 `.gitignore` 已忽略 `.swarm/`，把 cookie 放 `$HOME` 最稳）。
- cookie 会过期；`status` 返回登录页 HTML 就是过期信号，重新导出即可。

### 1.3 脚本骨架（69 行，可直接抄）

```bash
#!/usr/bin/env bash
set -euo pipefail
COOKIE_FILE="${CANNLAB_COOKIE_FILE:-$HOME/.swarm_cannlab_cookies.json}"
INSTANCE="${CANNLAB_INSTANCE:?需要实例 key}"
API="https://web-api.gitcode.com/score-proxy/api/v1/shop/third-party/resources"

# 多个同名 cookie 取第一个；拼成 "k=v; k=v"
cookie_header() {
  python3 - "$COOKIE_FILE" <<'PY'
import json,sys
seen={}
for c in json.load(open(sys.argv[1])):
    seen.setdefault(c['name'], c['value'])
print('; '.join(f"{k}={v}" for k,v in seen.items()))
PY
}
UA="Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
CURL() { curl -sS --max-time 30 -H "Cookie: $(cookie_header)" -H "User-Agent: ${UA}" \
    -H "Accept: application/json, text/plain, */*" -H "Origin: https://gitcode.com" \
    -H "Referer: https://gitcode.com/?tn=cannlab-environment" "$@"; }

case "${1:-status}" in
  status) CURL "${API}/${INSTANCE}" | python3 -c 'import json,sys;o=json.load(sys.stdin);o=o.get("content") or o.get("data") or o;print(json.dumps({k:o.get(k) for k in ("status","status_code","start_time","expire_time","used_duration","allowed_actions")},ensure_ascii=False,indent=1))' ;;
  start|stop)
    [[ "${2:-}" == "--yes" ]] || { echo "[ERR] 需要 --yes" >&2; exit 2; }
    CURL -X POST "${API}/${INSTANCE}/${1}"; echo
    sleep 5; CURL "${API}/${INSTANCE}" | python3 -c 'import json,sys;o=json.load(sys.stdin);o=o.get("content") or o.get("data") or o;print("status:",o.get("status"))' ;;
  *) echo "用法: $0 status|start|stop [--yes]" >&2; exit 2 ;;
esac
```

### 1.4 状态机与 3 个坑（都踩过）

```text
SHUTDOWN --start--> RUNNING --stop--> SHUTTING_DOWN --> SHUTDOWN
```

| # | 坑 | 现象 | 正确做法 |
| :-- | :--- | :--- | :--- |
| A1 | **在 `SHUTTING_DOWN` 期间 `start` 会假成功** | 接口返回 `status: RUNNING`，但机器永远起不来、ssh 不通，像配额耗尽 | 先 `status` 等到 `SHUTDOWN`，等 **≥60~90s** 再 `start`；起来后用 `ssh echo UP` 复核 |
| A2 | 只信接口 `status=RUNNING` | 接口说 RUNNING，ssh 还没起 | 轮询 `ssh -o ConnectTimeout=8 $HOST 'echo UP'`，最多 15 次 × 8s |
| A3 | 忘关实例烧卡时 | 跑完不关机，过夜扣费 | **任务收尾必跑 `stop --yes`**；`.swarm/cannlab_power.jsonl` 每次操作都追加，可审计 |

推荐封装成一个"等待就绪"的小函数：

```bash
wait_ssh() { for i in $(seq 1 15); do
  ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no "$HOST" 'echo UP' 2>/dev/null | grep -q UP && return 0; sleep 8; done; return 1; }
```

---

## 2. 通道 B：官网提交 / 查分（浏览器会话内 fetch）

### 2.1 为什么必须走浏览器

`cannjudge.cn` 的写接口**没有独立 token**，靠会话 Cookie + 同源；且提交页是 SPA + Monaco。
**结论：不要在 Node/Python 里另起 http 客户端**，直接在页面上下文 `fetch`，Cookie 由浏览器自动带。

### 2.2 三种传输层的等价写法（选你 agent 有的那个）

```javascript
// ── 方案 1：DSH ego 浏览器（本仓在用）
//   注意：ego_script 里的全局 fetch 是「页面门面」不是 window.fetch，
//   必须放进 page.evaluate 里用 window.fetch。
const r = await page.evaluate(async (body) => {
  const resp = await window.fetch('/api/submissions/submit', {
    method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body),
  });
  return { status: resp.status, text: await resp.text() };
}, payload);

// ── 方案 2：Playwright / Puppeteer
const r = await page.evaluate(async (body) => {
  const resp = await fetch('/api/submissions/submit', { method:'POST',
    headers:{'Content-Type':'application/json'}, body: JSON.stringify(body) });
  return { status: resp.status, text: await resp.text() };
}, payload);

// ── 方案 3：Chrome DevTools MCP
//   Runtime.evaluate 传同一个 async 函数即可；不要用 Network.fetch，CORS/preflight 会绕开会话
```

### 2.3 端点怎么发现的（可复用方法）

不要猜接口。打开目标页，然后读**页面实际发出的请求**：

```javascript
await page.evaluate(() =>
  performance.getEntriesByType('resource').map(e => e.name).filter(n => n.includes('/api/')));
```

这一步直接给出了本题的全部关键端点（见 §3 速查表）。

### 2.4 提交：payload 与 7 个 path（已验证 2026-12-09，多次成功）

```javascript
const OPP = 'confusion_transpose_d';            // snake_case 算子名
const PATHS = [
  `op_host/${OPP}_def.cpp`,
  `op_host/${OPP}_infershape.cpp`,
  `op_host/${OPP}_tiling.cpp`,
  `op_kernel/${OPP}_tiling_data.h`,
  `op_kernel/${OPP}_tiling_key.h`,
  `op_kernel/${OPP}.cpp`,
  `op_kernel/${OPP}.h`,
];
const files = PATHS.map(p => ({ path: p, content: fs.readFileSync(path.join(BUNDLE, path.basename(p)), 'utf8') }));
const payload = { userId: USER_ID, problemId: PROBLEM_ID, files };   // 只要这三个字段
// POST /api/submissions/submit → { code:0, data:{ submissionId } }
```

**path 一定带目录前缀**。验证方法：对任一历史提交 `GET /api/submissions/<id>`，返回里 `files[]` 带
`editable:true` 的那 7 条就是官方路径。

### 2.5 轮询与判定

```text
GET /api/submissions/<submissionId>
→ { status: "Running" | "Pass" | "Wrong Answer" | "Compile Error" | ...,
    result: [50 × { testcase_id, testcase_status, time, precision_ratio, best_time }] }
```

- 判题耗时 **4~8 分钟**；`status=Running` 时 `time` 全为 `null`，**不要**据此判断成功。
- 前 5 条是**可见用例**（`time/best_time` 可见），后 45 条是 `Hidden`（`time=null`）。
- 分数不在这个响应里 —— 要用 §2.6 的榜单接口取。

### 2.6 查分（三条，从细到粗）

```text
① 单题我的分与排名（最常用）
   GET /api/problems/<problemId>/ranking?q=<昵称>
   → rows[0]: { rank, score, submitter.nickname, team{team_name,team_id}, submission_id, result[50] }

② 队内每个成员在某题上的生效分（用于定位"是谁的分在生效"）
   GET /api/problems/<problemId>/ranking?size=100&page=<N>     ← 分页参数是 size + page
   遍历 pages，过滤 row.team.team_id === <你的 team_id>

③ 全队总分（团队榜）
   GET /api/submissions/contest/<contestId>/stats
   → [ { team{team_name,team_id}, submissionCount, attemptCount, passCount, score } × 921 ]
   自己排序取 rank；score 就是团队总分

④ 我的提交历史（某题）
   GET /api/submissions/user/<userId>/problem/<problemId>
   → [ { _id, ID, create_time, status } ]        // 只有元数据，分数要逐条 GET /api/submissions/<id>
```

**总分口径自检（重要）**：

```python
weighted = sum(score_i * weight_i for i in 10 题)   # weight ∈ {1,2,3}
assert abs(weighted - team_score) < 1               # 站点总分 = Σ(raw × 权重)
```

对不上就说明你读到的不是"生效分"，别急着下结论。

---

## 3. API 速查表

| 用途 | 方法与路径 | 关键返回 |
| :--- | :--- | :--- |
| 实例状态 | `GET  /score-proxy/api/v1/shop/third-party/resources/<key>` | `content.status` |
| 实例开机/关机 | `POST .../<key>/start`、`POST .../<key>/stop` | `status` |
| 题目元数据 | `GET /api/problems/<pid>` | 题面、50 个 `testcase_id`、配额 |
| 提交 | `POST /api/submissions/submit` | `data.submissionId` |
| 提交详情/轮询 | `GET /api/submissions/<sid>` | `status`、`result[50]`、`files[]`（含官方 path） |
| 单题排名/我的分 | `GET /api/problems/<pid>/ranking?q=<nick>[&size=100&page=N]` | `rows[].score/rank/team` |
| 团队总分榜 | `GET /api/submissions/contest/<cid>/stats` | `[].score`（含 team） |
| 赛事汇总 | `GET /api/submissions/contest/<cid>/stats?group=summary` | `{problemCount,participantCount,submissionCount}` |
| 分题统计 | `GET /api/submissions/contest/<cid>/stats?group=problem` | 每题 attempt/pass/submission |
| 我的提交历史 | `GET /api/submissions/user/<uid>/problem/<pid>` | `[{_id,create_time,status}]` |
| 参赛配额 | `GET /api/contests/<cid>/my-submission-quota` | 今日已用/剩余 |

`/api/problems/<pid>/template` 会返回 38 个模板文件，其中 `editable:true` 的 7 个就是提交边界。

---

## 4. 12 条踩坑清单（血账，逐条都有事故）

| # | 坑 | 后果 | 规避 |
| :-- | :--- | :--- | :--- |
| B1 | **用不完整 payload 试探写接口** | 一次 `{userId,problemId}` 的空 POST **真的产生了一次提交**，覆盖了当前最高分 | 写接口**零试探**；要摸 schema 就读 `GET /api/submissions/<历史id>` |
| B2 | 判题期间读 `time=null` | 误判为失败 | 只认 `status`；`Running` 就继续等（4~8 分钟） |
| B3 | **`ranking_submission_mode = latest`** | 任何一次"重提等价版本"都会覆盖更高分，团队分数无故下跌 | 提交前先查当前生效分，**新包必须 ≥ 当前分**；队伍约定"每题一个 owner" |
| B4 | 同码噪声 | 同一份代码两次提交可差 **±0.22 分** | 单次 ±0.3 的差异**不可判定**；要么同码多次取中位，要么只做能预测 ≥1 分的改动 |
| B5 | ego_script 里的 `fetch` | `TypeError: fetch is not a function`（是门面不是 window.fetch） | 一律放进 `page.evaluate(async()=>window.fetch(...))` |
| B6 | 分页参数写成 `size` / `current` | 永远返回第 1 页，过滤出一堆空结果 | `?size=100&page=N`；用 `pages` 判断总页数 |
| B7 | 直接 `curl` 官网接口 | 3xx 到登录页 / 403 | 官网走浏览器会话，别自建 http 客户端 |
| B8 | 只看自己 `q=<昵称>` 的分 | 看不到队友/others，误判"没人比我高" | 用 `team_id` 过滤全量分页 |
| B9 | 实例 `SHUTTING_DOWN` 时开机 | 假 RUNNING，机器永不起来 | 见 A1 |
| B10 | 判分噪声当成信号 | 为了 +0.2 反复提交，烧配额还掉分 | 见 B4；并做好台账 |
| B11 | 提交次数配额 | 50 次/天，用超当天不能再提 | 每次提交前查 `my-submission-quota`；先本地验证再提 |
| B12 | kernel 挂死时 bench 无限等 | 一次挂死烧 20 分钟卡时 | 采集命令套 `timeout 180`（本仓已加在 `matrix_bench_run.sh`） |

---

## 5. 最小落地 checklist（新 agent 照这个顺序做）

```text
□ 1. 装好浏览器工具（ego / Playwright / CDP 任一），能读页面、能执行 JS
□ 2. 导出 gitcode cookie → ~/.swarm_cannlab_cookies.json (600) → 跑 status 验证
□ 3. 实现 start/stop/status + wait_ssh（§1.3 + A1/A2）
□ 4. 导航到官网并确认已登录（人工登录一次，之后 auth_flush/持久化 profile）
□ 5. 用 performance entries 摸出 /api/ 端点，与 §3 速查表对照
□ 6. 用 GET /api/submissions/<历史id> 确认 7 个官方 path
□ 7. 实现 submit → 轮询 status → 用 ranking 拿 score/rank
□ 8. 实现 Σ(raw×权重) 自检，与 stats 团队总分对齐（§2.6）
□ 9. 把 §4 的 12 条写成 agent 的硬规则（尤其 B1/B3/B4）
□ 10. 每次提交/开关都追加日志（实例用 cannlab_power.jsonl，提交用 scores.jsonl）
```

---

## 6. 本仓现成资产（直接复用，不要重写）

| 资产 | 作用 |
| :--- | :--- |
| `scripts/cannlab_power.sh` | 通道 A 完整实现（status/start/stop + 审计日志） |
| `scripts/opdev` | `sync/build/test/sanitize/export`，含远端执行与 `submit_bundle` 导出 |
| `scripts/swarm/matrix_bench_run.sh` | 形状矩阵 bench（含 per-case 180s 超时兜底） |
| `.swarm/scores.jsonl` | 每次提交的分数台账（op/round/score/submission_id/note） |
| `docs/SUBMIT_AUTOMATION.md` | 早期探索记录（未验证项以本文为准） |

> 变更日期：2026-12-09。通道 A 与通道 B 的每条端点/字段均当日实测通过（当日提交 6 次、开关机 7 次，全部成功）。
