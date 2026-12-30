# Codex 与 Antigravity 双 AI 交接试点

目标：Max 给出一次任务授权后，由一个 AI 开发，另一个 AI 独立审查；问题自动返还原负责人，最多三轮。试点不监听任意 PR 评论，不自审，不自动合并、标记 Ready 或改变 CI。GitHub PR 和 Windows 实机验收仍按 AGENTS.md 执行。

## 本机启动

要求：Mac 上已登录的 Codex CLI、Google Antigravity CLI（`agy`，可放在 `~/.local/bin/agy`）、Git、Python 3.9 以上。无需安装第三方 Python 包。CLI 登录失败、权限不足、额度耗尽或超时均停止并留证，不关闭沙箱或跳过审批。

```sh
python3 tools/ai_handoff.py doctor
python3 tools/test_ai_handoff.py
```

Max 在仓库以外新建一份任务 JSON，指定经过确认的具体任务、负责人、可改路径、可独立运行的验收命令。验收命令直接执行，不使用 shell，不接受来自 PR 评论的任意指令。

```json
{
  "task": "在 docs/ai-handoff-pilot.md 添加一行试点说明：Develop once, review independently.",
  "owner": "antigravity",
  "slug": "handoff-pilot",
  "paths": ["docs/ai-handoff-pilot.md"],
  "checks": [["python3", "-c", "from pathlib import Path; assert 'Develop once, review independently.' in Path('docs/ai-handoff-pilot.md').read_text()"]]
}
```

先确认主仓库的 origin/main 引用与 GitHub 当前 main 一致，再执行：

```sh
python3 tools/ai_handoff.py run --repo ~/Projects/OpenInspect --task ~/handoff-task.json --run-dir ~/handoff-runs/pilot-001
```

每个运行目录不可复用，含独立开发克隆、独立审查克隆、完整测试与模型日志、events.jsonl 及通过时的 result.json。两种角色可对调。开发 AI 不负责 Git 提交；调度器在检查范围后创建独立提交。审查 AI 不得写入审查克隆，调度器重跑验收命令。仅在审查返回结构化 PASS、两套验收均通过、head 与 base 未变化时产出 LOCAL_CANDIDATE。ISSUES 回发原开发者；BLOCKED、重复补丁、越权、超时、基准更新都停止。禁止模型、密钥或契约文件进入自动流程。

## 发布与边界

LOCAL_CANDIDATE 不是可合并 PR：需要发布准确 head 的分支、挂接 Draft PR，核对远端 base/head 与必需 CI。默认不上传代码。Max 同意发布时，可在已登录 GitHub CLI （PATH 或 `~/.local/bin/gh` 可找到） 的环境中为上述 run 命令添加 `--publish`，本地通过后自动创建 Draft PR。已有本地候选可执行 `python3 tools/ai_handoff.py publish --repo ~/Projects/OpenInspect --run-dir ~/handoff-runs/pilot-001`。同名分支不同 head 时拒绝覆盖；相同 head 可恢复发布。已核验本机 gh 登录和读取 GitHub；自动发布分支与 Draft 流程的离线测试通过，未用一次性测试内容创建垃圾 PR。此入口不自动监听任意 GitHub 事件。只有明确授权的任务可启动，运行过程没有第三位 AI。不要将测试日志或客户图像等私人数据发布到公开 PR。

## 首次试点结果（2026-12-30）

Mac 实测 Antigravity CLI 1.6.6 开发、Codex CLI 0.167.1 审查：在独立克隆新增单行测试文档，开发/审查验收均通过，审查还逐字节验证了内容及唯一改动。候选 head `fc831a58010a64a191a7bbf9bcc314db6c0ed98e`，基准 `0ed7dc7735c47266452d9ca7d0d46c8e47187fdd`。试点未推到远程，不代表实际产品功能验证。角色互换时 Codex 完成开发，Antigravity 首次审查被 headless 命令审批拦截。未放宽权限；改为提供独立检出的实际差异和验收结果后，同一候选 `823d4ed453cd89818305035d5326e1092844f0a0` 的审查复测 PASS。期间一次 Google 用户信息请求 EOF 后如实重试。两次均未发布试点文档。离线测试覆盖阻塞后返修、新基准失效、重复补丁、文件范围、审查报告及 Draft 发布防覆盖校验。

本地调度器使用模型 CLI 的正常沙箱模式，不设权限全放行，也不保存密钥。模型的报告仍需结合日志、实际 diff 和真实运行验证；有限范围的本地测试不能替代工业相机、GPU、PLC、MES 或 Windows 实机验收。

参考：[PStack autopilot-stack](https://github.com/cursor/plugins/blob/main/pstack/skills/poteto-mode/playbooks/autopilot-stack.md)，[Antigravity CLI headless](https://antigravity.google/docs/cli/headless/)。
