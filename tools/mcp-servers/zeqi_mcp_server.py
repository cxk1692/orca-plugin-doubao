"""Lightweight stdio MCP bridge for local ZeQi (择栖) job workbench.

Strictly enforces loopback-only access to http://127.0.0.1:9527 with explicit
least-privilege security boundaries (18 tools total):
- 11 read-only query / pitfall dry-run tools (backward compatible)
- 1 controlled rule-feedback write tool (zeqi_submit_rule_feedback)
- 4 controlled-delivery read-only / dry-run tools
  (guard status, resume approval status, two-phase dry-run preparation, batch status)
- 2 controlled-delivery execution / emergency-stop tools
  (requires one-time planToken issued by backend 9-gate dry-run; physically NO
  privilege to approve/revoke resumes, mutate delivery-guard thresholds, or enable auto_greet)
"""
from __future__ import annotations

import json
import os
from ipaddress import ip_address
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import mcp_stdio_bootstrap as bootstrap


class _Attrs(dict):
    pass


class types:  # wire-format dict factories (see mcp_stdio_bootstrap)
    ToolAnnotations = _Attrs

    @staticmethod
    def Tool(**kw):
        return kw

    @staticmethod
    def TextContent(**kw):
        return kw

DEFAULT_BASE_URL = os.environ.get("ZEQI_URL") or "http://127.0.0.1:9527"
DEFAULT_DATA_DIR = Path(os.environ.get("ZEQI_DATA_DIR") or r"E:\Workbenches\zeqi\data").resolve()


def validate_base(value: str) -> str:
    value = value.rstrip("/")
    parsed = urlsplit(value)
    host = parsed.hostname or ""
    try:
        local = ip_address(host).is_loopback
    except ValueError:
        local = host == "localhost"
    if not local or parsed.scheme not in {"http", "https"} or parsed.username or parsed.password:
        raise ValueError("ZEQI_URL 必须为本机回环地址（如 http://127.0.0.1:9527）")
    return value


async def _get_json(base: str, path: str, params: dict[str, Any] | None = None) -> Any:
    import httpx

    try:
        async with httpx.AsyncClient(
            base_url=validate_base(base),
            timeout=30,
            follow_redirects=False,
            trust_env=False,
        ) as client:
            resp = await client.get(path, params=params)
        if resp.status_code != 200:
            raise ValueError(f"ZeQi 返回 HTTP {resp.status_code}: {resp.text[:240]}")
        return resp.json()
    except httpx.HTTPError as exc:
        raise ValueError("连接本地择栖（ZeQi）服务失败，请确认 http://127.0.0.1:9527 已启动") from exc


async def _post_json(base: str, path: str, payload: dict[str, Any]) -> Any:
    import httpx

    try:
        async with httpx.AsyncClient(
            base_url=validate_base(base),
            timeout=30,
            follow_redirects=False,
            trust_env=False,
        ) as client:
            resp = await client.post(path, json=payload)
        if resp.status_code not in (200, 201):
            raise ValueError(f"ZeQi 返回 HTTP {resp.status_code}: {resp.text[:240]}")
        return resp.json()
    except httpx.HTTPError as exc:
        raise ValueError("连接本地择栖（ZeQi）服务失败，请确认 http://127.0.0.1:9527 已启动") from exc


def _read_local_json(filename: str) -> Any:
    target = (DEFAULT_DATA_DIR / filename).resolve()
    try:
        target.relative_to(DEFAULT_DATA_DIR)
    except ValueError as exc:
        raise ValueError("路径越界") from exc
    if not target.is_file():
        return {"exists": False, "path": str(target)}
    return json.loads(target.read_text(encoding="utf-8"))


def build_server(base: str = DEFAULT_BASE_URL):
    base = validate_base(base)

    def list_tools() -> list[dict]:
        ro = types.ToolAnnotations(readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False)
        return [
            types.Tool(
                name="zeqi_health",
                description="检查择栖（ZeQi）本地服务运行状态、版本及 Boss 只读安全模式（autoGreet=0）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_overview",
                description="获取择栖首页总览数据（各求职方向、待看岗位与监控状态，只读）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "trackId": {"type": "integer", "description": "可选：指定求职方向 ID"},
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_list_tracks",
                description="列出择栖中的所有多方向求职赛道（Job Tracks）及评分策略预设（只读）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_get_profile",
                description="读取择栖当前求职偏好画像（目标岗位、薪资区间、核心技能、红线规则、激活简历，只读）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_list_resumes",
                description="列出择栖本地简历中心已导入的所有母版与定制简历档案（只读）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_list_recommendations",
                description="按平台查询择栖已采集并完成 10 维打分的推荐岗位列表（只读，不触发打招呼/投递）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {
                            "type": "string",
                            "description": "平台标识：boss | zhilian | liepin | job51 | soe | wpin（默认 boss）",
                        },
                        "page": {"type": "integer", "description": "页码（默认 1）"},
                        "pageSize": {"type": "integer", "description": "每页数量（默认 20，最大 50）"},
                        "grade": {"type": "string", "description": "可选评级筛选：S | A | B | C | D"},
                        "keyword": {"type": "string", "description": "可选岗位/公司关键词筛选"},
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_market_insights",
                description="查询择栖市场行情统计（同城薪资分位、技能需求热榜，只读）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {
                            "type": "string",
                            "description": "可选平台：all | boss | zhilian | liepin | job51 | soe | wpin（默认 all）",
                        },
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_get_migrated_career_profile",
                description="读取从 boss-xray-mvp 迁移过来的个人结构化求职画像与母版简历 JSON（只读参考，用于生成招呼语/简历优化草稿）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_custom_rules_status",
                description="查看 custom_rules 避坑规则包当前版本、SHA-256 哈希、启用状态、拦截模式及 10 条赛道豁免配置（只读）。",
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_dry_run_pitfall_check",
                description="对单条岗位进行实时四维排雷与分级试算，返回 HARD_VETO/WARN/PASS、命中分类与原文片段、独苗正向徽章、3 条面试核验题及可选招呼语去 AI 味质检（纯计算只读，不落库不触发投递）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "title": {"type": "string", "description": "岗位标题"},
                        "companyName": {"type": "string", "description": "公司名称"},
                        "salary": {"type": "string", "description": "薪资范围（如 10-15K）"},
                        "degree": {"type": "string", "description": "学历要求（如 大专/本科）"},
                        "experience": {"type": "string", "description": "经验要求"},
                        "location": {"type": "string", "description": "工作地点"},
                        "industry": {"type": "string", "description": "所属行业"},
                        "companyScale": {"type": "string", "description": "公司规模（如 100-499人）"},
                        "hrName": {"type": "string", "description": "招聘者姓名"},
                        "hrPosition": {"type": "string", "description": "招聘者头衔（如 人事专员/总经理/猎头）"},
                        "hrActiveStatus": {"type": "string", "description": "HR 活跃状态（如 今日活跃/半年前活跃）"},
                        "jobDescription": {"type": "string", "description": "完整 JD 文本"},
                        "jobLabels": {"type": "array", "items": {"type": "string"}, "description": "岗位福利/技能标签列表"},
                        "businessStatus": {"type": "string", "description": "可选：工商经营状态（存续/注销等）"},
                        "businessScope": {"type": "string", "description": "可选：工商经营范围"},
                        "publicBgText": {"type": "string", "description": "可选：公开司法/欠薪检索文本"},
                        "daysListed": {"type": "integer", "description": "可选：挂招天数"},
                        "posterJobCount": {"type": "integer", "description": "可选：该招聘者挂招岗位数"},
                        "sameTitleCount": {"type": "integer", "description": "可选：同社重名岗位组数"},
                        "companyOpenJobsCount": {"type": "integer", "description": "可选：同社在招总岗数"},
                        "companyRdJobsCount": {"type": "integer", "description": "可选：同社技术/研发岗数"},
                        "companyMfgSalesShare": {"type": "number", "description": "可选：制造+销售岗占比（0~1）"},
                        "companySalesMedianK": {"type": "number", "description": "可选：同社销售岗薪资中位数(K)"},
                        "trackId": {"type": "integer", "description": "可选：赛道 ID（1-10，用于触发赛道豁免）"},
                        "trackName": {"type": "string", "description": "可选：赛道名称"},
                        "userDegree": {"type": "string", "description": "可选：本人学历（默认 大专）"},
                        "hardFloorSalaryK": {"type": "number", "description": "可选：底薪红线(K，默认 7)"},
                        "greetingText": {"type": "string", "description": "可选：待质检的招呼语文本（输出 AI 味评分与结构红线）"},
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_submit_rule_feedback",
                description="回写投递漏斗结果或规则误杀/漏杀/评分偏差复盘记录到 custom_rule_feedback（受控写库，绝不触碰 auto_greet 或自动投递）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {"type": "string", "description": "平台：boss | zhilian | liepin | job51 | soe | wpin（默认 boss）"},
                        "jobKey": {"type": "string", "description": "岗位唯一键（可选，未提供时按公司+岗位自动生成）"},
                        "companyName": {"type": "string", "description": "公司名称"},
                        "jobName": {"type": "string", "description": "岗位名称"},
                        "externalSource": {"type": "string", "description": "来源：MCP | BOSS_APP | MANUAL | EXTENSION（默认 MCP）"},
                        "actualOutcome": {
                            "type": "string",
                            "description": "复盘结论：REPLIED | NO_REPLY | INTERVIEW | OFFER | GHOST_CONFIRMED | GRUNT_CONFIRMED | FALSE_POSITIVE | FALSE_NEGATIVE | SCORE_BIAS",
                        },
                        "confirmedFlags": {"type": "array", "items": {"type": "string"}, "description": "实测确认的标签（如 实际单休/实际外包/独苗真香）"},
                        "falsePositiveRuleIds": {"type": "array", "items": {"type": "string"}, "description": "被确认误杀的规则 ID 列表"},
                        "suggestedTerms": {"type": "array", "items": {"type": "string"}, "description": "建议补充或移除的避坑词条"},
                        "salaryOfferedK": {"type": "number", "description": "可选：实谈/Offer 月薪(K)"},
                        "notes": {"type": "string", "description": "详细复盘说明"},
                    },
                    "required": ["actualOutcome"],
                    "additionalProperties": False,
                },
                annotations=types.ToolAnnotations(
                    readOnlyHint=False,
                    destructiveHint=False,
                    idempotentHint=False,
                    openWorldHint=False,
                ),
            ),
            types.Tool(
                name="zeqi_list_rule_feedback",
                description="查询并按结果类型聚合近期避坑规则复盘反馈记录，支撑定期迭代 custom_rules/rules-v1.json（只读）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "outcome": {"type": "string", "description": "可选：按 actualOutcome 筛选（如 FALSE_POSITIVE / FALSE_NEGATIVE / SCORE_BIAS）"},
                        "platform": {"type": "string", "description": "可选：按平台筛选"},
                        "limit": {"type": "integer", "description": "返回条数上限（默认 50，最大 200）"},
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_delivery_guard_status",
                description="查询受控自动投递防风控门槛实时状态（enabled 总开关、允许时段、批/时/日剩余预算、24h 风控冷却、批间冷却与默认载体模式，只读）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {
                            "type": "string",
                            "description": "可选：目标平台（默认 boss）",
                        },
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_list_resume_approvals",
                description="查询全部 10 条赛道简历绑定与老板审批实时验签状态（APPROVED/PENDING/REVOKED/HASH_MISMATCH/IMAGE_HASH_MISMATCH/EXPIRED/UNBOUND，只读；审批与吊销仅限本机 approve_resume.ps1 脚本）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {
                            "type": "string",
                            "description": "可选：目标平台（默认 boss）",
                        },
                        "trackId": {
                            "type": "integer",
                            "description": "可选：仅查看指定赛道 ID（1-10）",
                        },
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_prepare_controlled_delivery",
                description="受控自动投递两阶段试算（Dry-Run）：执行全部 8 道硬闸门校验（总开关、时段/冷却/预算、赛道简历强制绑定、老板审批与 SHA-256 防篡改锁、岗位去重与黑名单、HARD_VETO 写死阻断/PASS 批量/WARN 仅单条人工二次确认、招呼语去 AI 味质检），全部通过才签发 10 分钟一次性 planToken，不启动浏览器不实投（只读试算）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {
                            "type": "string",
                            "description": "目标平台（默认 boss）",
                        },
                        "trackId": {
                            "type": "integer",
                            "description": "必填：目标赛道 ID（强制校验该赛道已绑定并经老板审批的专属简历）",
                        },
                        "items": {
                            "type": "array",
                            "description": "拟投岗位明细（保守档单批最多 5 条；若含 WARN 黄线岗位仅允许单条且必须显式人工二次确认）",
                            "items": {
                                "type": "object",
                                "properties": {
                                    "jobId": {"type": "integer", "description": "必填：岗位表自增 ID"},
                                    "greetingText": {"type": "string", "description": "必填：定制招呼语（25~90 字、无 Markdown、aiSmellScore=0）"},
                                    "resumeId": {"type": "integer", "description": "可选：显式校验的简历 ID（必须与赛道绑定简历一致，跨赛道即拒）"},
                                    "acknowledgeWarn": {"type": "boolean", "description": "可选：单条 WARN 黄线岗位人工二次确认开关（批量多条禁止含 WARN）"},
                                    "warnConfirmNote": {"type": "string", "description": "可选：单条 WARN 人工确认备注（acknowledgeWarn=true 时必填）"},
                                },
                                "required": ["jobId", "greetingText"],
                                "additionalProperties": False,
                            },
                        },
                    },
                    "required": ["trackId", "items"],
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_execute_controlled_delivery",
                description="凭 zeqi_prepare_controlled_delivery 签发的一次性 planToken 启动受控串行投递（执行前后端再次核验总开关、预算、实时简历/图片 SHA-256 审批锁，批中条间随机延迟 18~45 秒、连败 2 次或遇风控自动 24h 熔断；本工具物理无审批权）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "planToken": {"type": "string", "description": "必填：干跑试算通过后签发的一次性计划令牌"},
                        "confirmSummary": {"type": "string", "description": "可选：本次执行摘要确认备注"},
                    },
                    "required": ["planToken"],
                    "additionalProperties": False,
                },
                annotations=types.ToolAnnotations(
                    readOnlyHint=False,
                    destructiveHint=False,
                    idempotentHint=False,
                    openWorldHint=False,
                ),
            ),
            types.Tool(
                name="zeqi_controlled_delivery_status",
                description="查询当前受控自动投递批次实时进度快照与近期 custom_delivery_audit 审计明细（只读）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {"type": "string", "description": "可选：目标平台（默认 boss）"},
                        "runId": {"type": "string", "description": "可选：按批次 runId 筛选审计明细"},
                        "limit": {"type": "integer", "description": "返回审计条数上限（默认 30，最大 200）"},
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="zeqi_stop_controlled_delivery",
                description="向运行中的受控自动投递队列发送急停信号，当前条收尾后立即停止并跳过剩余岗位（安全急停，不修改审批或配置）。",
                inputSchema={
                    "type": "object",
                    "properties": {
                        "platform": {"type": "string", "description": "可选：目标平台（默认 boss）"},
                        "runId": {"type": "string", "description": "可选：指定急停的批次 runId"},
                    },
                    "additionalProperties": False,
                },
                annotations=types.ToolAnnotations(
                    readOnlyHint=False,
                    destructiveHint=False,
                    idempotentHint=True,
                    openWorldHint=False,
                ),
            ),
        ]

    async def call_tool(name: str, arguments: dict[str, Any] | None) -> list:
        args = arguments or {}
        if name == "zeqi_health":
            health = await _get_json(base, "/api/health")
            boss_cfg = await _get_json(base, "/api/boss/config")
            cfg = boss_cfg.get("config") or {}
            result = {
                "health": health,
                "safety": {
                    "localAccessGuard": "enabled (loopback-only)",
                    "bossAutoGreet": cfg.get("autoGreet"),
                    "bossMonitorEnabled": cfg.get("monitorEnabled"),
                    "mode": "read_only_assist" if not cfg.get("autoGreet") else "auto_greet_enabled",
                },
            }
        elif name == "zeqi_overview":
            params = {}
            if args.get("trackId") is not None:
                params["trackId"] = int(args["trackId"])
            summary = await _get_json(base, "/api/overview/summary", params=params)
            monitor = await _get_json(base, "/api/overview/monitor-status")
            result = {"summary": summary, "monitorStatus": monitor}
        elif name == "zeqi_list_tracks":
            result = await _get_json(base, "/api/tracks")
        elif name == "zeqi_get_profile":
            data = await _get_json(base, "/api/scoring/profile")
            result = {
                "profile": data.get("profile"),
                "activeResume": data.get("activeResume"),
                "resumeCount": data.get("resumeCount"),
            }
        elif name == "zeqi_list_resumes":
            result = await _get_json(base, "/api/resumes")
        elif name == "zeqi_list_recommendations":
            pf = str(args.get("platform") or "boss").strip().lower()
            if pf not in {"boss", "zhilian", "liepin", "job51", "soe", "wpin"}:
                raise ValueError(f"不支持的平台标识：{pf}")
            params: dict[str, Any] = {
                "page": max(1, int(args.get("page") or 1)),
                "pageSize": max(1, min(int(args.get("pageSize") or 20), 50)),
            }
            if args.get("grade"):
                params["grade"] = str(args["grade"]).strip().upper()
            if args.get("keyword"):
                params["keyword"] = str(args["keyword"]).strip()
            result = await _get_json(base, f"/api/scoring/{pf}/recommendations", params=params)
        elif name == "zeqi_market_insights":
            pf = str(args.get("platform") or "all").strip().lower()
            path = "/api/scoring/all/market-insights" if pf == "all" else f"/api/scoring/{pf}/market-insights"
            result = await _get_json(base, path)
        elif name == "zeqi_get_migrated_career_profile":
            result = {
                "career_profile": _read_local_json("migrated_career_profile.json"),
                "master_resume": _read_local_json("migrated_master_resume.json"),
            }
        elif name == "zeqi_custom_rules_status":
            result = await _get_json(base, "/api/custom-rules/status")
        elif name == "zeqi_dry_run_pitfall_check":
            result = await _post_json(base, "/api/custom-rules/dry-run", args)
        elif name == "zeqi_submit_rule_feedback":
            payload = dict(args)
            payload.setdefault("externalSource", "MCP")
            payload.setdefault("platform", "boss")
            result = await _post_json(base, "/api/custom-rules/feedback", payload)
        elif name == "zeqi_list_rule_feedback":
            params = {"limit": max(1, min(int(args.get("limit") or 50), 200))}
            if args.get("outcome"):
                params["outcome"] = str(args["outcome"]).strip().upper()
            if args.get("platform"):
                params["platform"] = str(args["platform"]).strip().lower()
            result = await _get_json(base, "/api/custom-rules/feedback", params=params)
        elif name == "zeqi_delivery_guard_status":
            params = {"platform": str(args.get("platform") or "boss").strip().lower()}
            result = await _get_json(base, "/api/custom-rules/delivery/guard-status", params=params)
        elif name == "zeqi_list_resume_approvals":
            params = {"platform": str(args.get("platform") or "boss").strip().lower()}
            if args.get("trackId") is not None:
                params["trackId"] = int(args["trackId"])
            result = await _get_json(base, "/api/custom-rules/resume-approvals", params=params)
        elif name == "zeqi_prepare_controlled_delivery":
            payload: dict[str, Any] = {
                "platform": str(args.get("platform") or "boss").strip().lower(),
                "trackId": int(args["trackId"]),
                "items": list(args.get("items") or []),
            }
            result = await _post_json(base, "/api/custom-rules/delivery/dry-run", payload)
        elif name == "zeqi_execute_controlled_delivery":
            payload = {"planToken": str(args.get("planToken") or "").strip()}
            if args.get("confirmSummary") is not None:
                payload["confirmSummary"] = str(args["confirmSummary"])
            result = await _post_json(base, "/api/custom-rules/delivery/execute", payload)
        elif name == "zeqi_controlled_delivery_status":
            params = {
                "platform": str(args.get("platform") or "boss").strip().lower(),
                "limit": max(1, min(int(args.get("limit") or 30), 200)),
            }
            if args.get("runId"):
                params["runId"] = str(args["runId"]).strip()
            result = await _get_json(base, "/api/custom-rules/delivery/status", params=params)
        elif name == "zeqi_stop_controlled_delivery":
            payload = {"platform": str(args.get("platform") or "boss").strip().lower()}
            if args.get("runId"):
                payload["runId"] = str(args["runId"]).strip()
            result = await _post_json(base, "/api/custom-rules/delivery/stop", payload)
        else:
            raise ValueError(f"未知工具：{name}")

        return [types.TextContent(type="text", text=json.dumps(result, ensure_ascii=False, indent=2))]

    return _Handlers(list_tools, call_tool)


class _Handlers:
    def __init__(self, list_tools, call_tool):
        self._list_tools = list_tools
        self._call_tool = call_tool

    def tools(self) -> list[dict]:
        return self._list_tools()

    async def call(self, name: str, arguments: dict[str, Any] | None) -> list:
        return await self._call_tool(name, arguments)


if __name__ == "__main__":
    bootstrap.run(build_server(DEFAULT_BASE_URL), "zeqi")
