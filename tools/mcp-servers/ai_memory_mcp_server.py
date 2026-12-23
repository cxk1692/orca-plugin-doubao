"""Local stdio MCP server for the Obsidian AI Memory Vault (H:\\AI记忆库 / /mnt/h/AI记忆库).

New 3-category vault architecture (1 index + 3 active categories):
- MEMORY_INDEX.md: sole vault index
- 01_助手_帖子与文章/ (@助手)
- 02_开发_项目与测试/ (@开发)
- 03_运营_内容与素材/ (@运营)
- _archive_*/: cold archive (excluded from default list/search/recent; explicit read-only path tracing allowed)
- _credentials/: hard-blocked for both read and write

Safety guarantees:
- Read tools are strictly jailed to the vault root and hard-block _credentials/ and internal system dirs.
- Write tools (memory_capture_inbox, memory_save_card) are strictly create-only
  using exclusive file creation ("x" mode): NEVER overwrite or delete any existing file.
- Write tools route ONLY into the 3 active categories (with optional jailed subdir), NEVER recreate legacy
  00-收件箱/ or 30-记忆卡片/ directories, and NEVER write into _credentials/ or _archive_*/.
"""
from __future__ import annotations

import json
import os
import re
from datetime import datetime
from pathlib import Path
from typing import Any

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

DEFAULT_VAULT_ROOT = Path(os.environ.get("AI_MEMORY_VAULT_PATH") or r"H:\AI记忆库").resolve()
ALLOWED_EXTS = {".md", ".txt", ".json", ".yaml", ".yml", ".csv"}
SKIP_DIRS = {".obsidian", ".git", ".trash", "node_modules", "__pycache__", "_credentials"}
SKIP_DIRS_LOWER = {d.lower() for d in SKIP_DIRS}
ARCHIVE_PREFIX = "_archive"
INDEX_FILENAME = "MEMORY_INDEX.md"

ACTIVE_CATEGORIES = (
    "01_助手_帖子与文章",
    "02_开发_项目与测试",
    "03_运营_内容与素材",
)
DEFAULT_CATEGORY = ACTIVE_CATEGORIES[0]

CATEGORY_ALIASES: dict[str, str] = {
    # 01 助手
    "01": "01_助手_帖子与文章",
    "1": "01_助手_帖子与文章",
    "助手": "01_助手_帖子与文章",
    "@助手": "01_助手_帖子与文章",
    "01_助手_帖子与文章": "01_助手_帖子与文章",
    "01_个人读感": "01_助手_帖子与文章",  # legacy alias compatibility
    # 02 开发
    "02": "02_开发_项目与测试",
    "2": "02_开发_项目与测试",
    "开发": "02_开发_项目与测试",
    "@开发": "02_开发_项目与测试",
    "02_开发_项目与测试": "02_开发_项目与测试",
    "02_账号与项目实战": "02_开发_项目与测试",  # legacy alias compatibility
    # 03 运营
    "03": "03_运营_内容与素材",
    "3": "03_运营_内容与素材",
    "运营": "03_运营_内容与素材",
    "@运营": "03_运营_内容与素材",
    "03_运营_内容与素材": "03_运营_内容与素材",
    "03_外部参考与素材": "03_运营_内容与素材",  # legacy alias compatibility
}


def _is_skipped_dir(name: str) -> bool:
    return name.lower() in SKIP_DIRS_LOWER


def _is_archive_dir(name: str) -> bool:
    return name.lower().startswith(ARCHIVE_PREFIX)


def _resolve_category(category: str | None, default: str = DEFAULT_CATEGORY) -> str:
    raw = (category or "").strip().strip("/\\")
    if not raw:
        return default
    mapped = CATEGORY_ALIASES.get(raw) or CATEGORY_ALIASES.get(raw.lower())
    if mapped:
        return mapped
    raise ValueError(
        "不支持的分类目录：请传入 01 / 02 / 03 或三大类名称"
        "（01_助手_帖子与文章、02_开发_项目与测试、03_运营_内容与素材）"
    )


def _safe_resolve(rel_path: str) -> Path:
    root = DEFAULT_VAULT_ROOT
    target = (root / rel_path).resolve()
    try:
        rel_parts = target.relative_to(root).parts
    except ValueError as exc:
        raise ValueError("路径越界：仅允许访问记忆库根目录内的文件") from exc
    if any(_is_skipped_dir(part) for part in rel_parts):
        raise ValueError("禁止访问凭据或内部系统目录")
    return target


def _resolve_write_dir(category: str | None, subdir: str = "") -> tuple[str, Path]:
    cat = _resolve_category(category, default=DEFAULT_CATEGORY)
    cat_dir = _safe_resolve(cat)
    sub = (subdir or "").strip().strip("/\\")
    if not sub:
        return cat, cat_dir
    target = (cat_dir / sub).resolve()
    try:
        rel_inside = target.relative_to(cat_dir).parts
    except ValueError as exc:
        raise ValueError("写入子目录越界：subdir 必须位于所选大类目录内") from exc
    if any(_is_skipped_dir(part) or _is_archive_dir(part) for part in rel_inside):
        raise ValueError("禁止写入凭据、系统目录或冷归档目录")
    return cat, target


def _safe_slug(text: str, max_len: int = 60) -> str:
    cleaned = re.sub(r'[<>:"/\\|?*\x00-\x1f]+', "-", (text or "").strip())
    cleaned = re.sub(r"\s+", "-", cleaned).strip("-.")
    if not cleaned:
        cleaned = "untitled"
    return cleaned[:max_len].rstrip("-.")


def _q(val: str) -> str:
    s = str(val or "").replace("\\", "\\\\").replace('"', '\\"').replace("\r", " ").replace("\n", " ").strip()
    return f'"{s}"'


def _create_unique_markdown(target_dir: Path, base_stem: str, content: str) -> Path:
    """Create a brand-new Markdown file using exclusive open('x'). NEVER overwrites."""
    resolved_dir = target_dir.resolve()
    try:
        rel_dir = resolved_dir.relative_to(DEFAULT_VAULT_ROOT)
    except ValueError as exc:
        raise ValueError("写入目标目录越界") from exc
    if not rel_dir.parts or rel_dir.parts[0] not in ACTIVE_CATEGORIES:
        raise ValueError("仅允许写入三大活跃分类目录（01/02/03）内")
    if any(_is_skipped_dir(part) or _is_archive_dir(part) for part in rel_dir.parts):
        raise ValueError("禁止写入凭据、系统目录或冷归档目录")

    resolved_dir.mkdir(parents=True, exist_ok=True)
    for idx in range(0, 100):
        name = f"{base_stem}.md" if idx == 0 else f"{base_stem}-{idx + 1}.md"
        candidate = (resolved_dir / name).resolve()
        candidate.relative_to(resolved_dir)
        try:
            with open(candidate, "x", encoding="utf-8", newline="\n") as fh:
                fh.write(content)
            return candidate
        except FileExistsError:
            continue
    raise ValueError("同名文件过多，无法分配唯一文件名，已中止写入以防覆盖")


def _count_markdown_files(base: Path) -> int:
    count = 0
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames[:] = [d for d in dirnames if not _is_skipped_dir(d)]
        for fname in filenames:
            if fname.lower().endswith(".md"):
                count += 1
    return count


def _iter_active_notes():
    """Yield MEMORY_INDEX.md and all allowed notes inside the 3 active categories."""
    index_path = DEFAULT_VAULT_ROOT / INDEX_FILENAME
    if index_path.is_file():
        yield index_path
    for cat in ACTIVE_CATEGORIES:
        cat_dir = DEFAULT_VAULT_ROOT / cat
        if not cat_dir.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(cat_dir):
            dirnames[:] = [d for d in dirnames if not _is_skipped_dir(d) and not _is_archive_dir(d)]
            for fname in filenames:
                p = Path(dirpath) / fname
                if p.suffix.lower() in ALLOWED_EXTS:
                    yield p


def _iter_notes(subdir: str = ""):
    sub = (subdir or "").strip().strip("/\\")
    if not sub:
        yield from _iter_active_notes()
        return

    mapped = CATEGORY_ALIASES.get(sub) or CATEGORY_ALIASES.get(sub.lower())
    target_rel = mapped if mapped else sub
    base = _safe_resolve(target_rel)
    if not base.exists():
        return
    if base.is_file():
        if base.suffix.lower() in ALLOWED_EXTS:
            yield base
        return

    rel_parts = base.relative_to(DEFAULT_VAULT_ROOT).parts
    explicit_archive = any(_is_archive_dir(part) for part in rel_parts)
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames[:] = [
            d for d in dirnames
            if not _is_skipped_dir(d) and (explicit_archive or not _is_archive_dir(d))
        ]
        for fname in filenames:
            p = Path(dirpath) / fname
            if p.suffix.lower() in ALLOWED_EXTS:
                yield p


def _list_structure() -> dict[str, Any]:
    root = DEFAULT_VAULT_ROOT
    if not root.exists():
        return {"exists": False, "vault_path": str(root)}

    active_dirs = []
    archived_dirs = []
    other_dirs = []
    root_files = []
    total_active_md = 0

    for entry in sorted(root.iterdir(), key=lambda x: x.name):
        if _is_skipped_dir(entry.name):
            continue
        if entry.is_dir():
            md_count = _count_markdown_files(entry)
            if _is_archive_dir(entry.name):
                archived_dirs.append({
                    "name": entry.name,
                    "markdown_files": md_count,
                    "note": "冷封存归档区（默认排除出日常检索与统计，显式路径可只读溯源）",
                })
            elif entry.name in ACTIVE_CATEGORIES:
                subdirs = []
                for child in sorted(entry.iterdir(), key=lambda x: x.name):
                    if child.is_dir() and not _is_skipped_dir(child.name) and not _is_archive_dir(child.name):
                        subdirs.append({
                            "name": child.name,
                            "markdown_files": _count_markdown_files(child),
                        })
                total_active_md += md_count
                active_dirs.append({
                    "name": entry.name,
                    "markdown_files": md_count,
                    "subdirectories": subdirs,
                })
            else:
                other_dirs.append({"name": entry.name, "markdown_files": md_count})
        elif entry.is_file() and entry.suffix.lower() in ALLOWED_EXTS:
            root_files.append({
                "name": entry.name,
                "size": entry.stat().st_size,
                "is_index": entry.name == INDEX_FILENAME,
            })

    # Ensure MEMORY_INDEX.md appears first in root_files
    root_files.sort(key=lambda f: (not f["is_index"], f["name"]))
    if (root / INDEX_FILENAME).is_file():
        total_active_md += 1

    result: dict[str, Any] = {
        "exists": True,
        "vault_path": str(root),
        "mode": "read_plus_safe_append_only",
        "index_file": INDEX_FILENAME,
        "active_categories": list(ACTIVE_CATEGORIES),
        "write_zones": [f"{c}/" for c in ACTIVE_CATEGORIES],
        "total_active_markdown_files": total_active_md,
        "root_files": root_files,
        "directories": active_dirs,
        "archived_directories": archived_dirs,
    }
    if other_dirs:
        result["other_directories"] = other_dirs
    return result


def _search_vault(query: str, subdir: str = "", limit: int = 15) -> dict[str, Any]:
    q = (query or "").strip()
    if not q:
        raise ValueError("query 不能为空")
    limit = max(1, min(int(limit or 15), 50))
    terms = [t.lower() for t in re.split(r"\s+", q) if t.strip()]
    hits: list[dict[str, Any]] = []

    sub = (subdir or "").strip().strip("/\\")
    effective_subdir = (CATEGORY_ALIASES.get(sub) or CATEGORY_ALIASES.get(sub.lower()) or sub) if sub else ""

    for note in _iter_notes(effective_subdir):
        rel = note.relative_to(DEFAULT_VAULT_ROOT).as_posix()
        rel_low = rel.lower()
        try:
            text = note.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        text_low = text.lower()
        score = 0
        for term in terms:
            if term in rel_low:
                score += 5
            count = text_low.count(term)
            if count:
                score += min(count, 10)
        if score <= 0:
            continue

        first_pos = min((text_low.find(t) for t in terms if text_low.find(t) >= 0), default=0)
        start = max(0, first_pos - 80)
        end = min(len(text), first_pos + 240)
        snippet = text[start:end].replace("\r\n", "\n").strip()

        hits.append({
            "path": rel,
            "score": score,
            "size": note.stat().st_size,
            "snippet": snippet,
        })

    hits.sort(key=lambda x: (-x["score"], x["path"]))
    return {
        "query": q,
        "subdir": effective_subdir,
        "scope": effective_subdir or f"{INDEX_FILENAME} + 三大类目录（默认排除 _archive_* 与 _credentials/）",
        "total_matches": len(hits),
        "results": hits[:limit],
    }


def _read_note(rel_path: str, start_line: int = 1, max_lines: int = 200) -> dict[str, Any]:
    target = _safe_resolve(rel_path)
    if not target.is_file():
        raise ValueError(f"文件不存在：{rel_path}")
    if target.suffix.lower() not in ALLOWED_EXTS:
        raise ValueError(f"不支持的文件类型：{target.suffix}")
    lines = target.read_text(encoding="utf-8", errors="ignore").splitlines()
    start_idx = max(0, int(start_line or 1) - 1)
    max_lines = max(1, min(int(max_lines or 200), 600))
    sliced = lines[start_idx : start_idx + max_lines]
    return {
        "path": target.relative_to(DEFAULT_VAULT_ROOT).as_posix(),
        "total_lines": len(lines),
        "start_line": start_idx + 1,
        "end_line": start_idx + len(sliced),
        "content": "\n".join(sliced),
    }


def _recent_cards(limit: int = 20, category: str = "") -> dict[str, Any]:
    limit = max(1, min(int(limit or 20), 50))
    cat_filter = _resolve_category(category, default="") if (category or "").strip() else ""
    target_cats = (cat_filter,) if cat_filter else ACTIVE_CATEGORIES

    candidates: list[tuple[float, str, Path]] = []
    for cat in target_cats:
        cat_dir = _safe_resolve(cat)
        if not cat_dir.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(cat_dir):
            dirnames[:] = [d for d in dirnames if not _is_skipped_dir(d) and not _is_archive_dir(d)]
            for fname in filenames:
                if not fname.lower().endswith(".md"):
                    continue
                p = Path(dirpath) / fname
                try:
                    mtime = p.stat().st_mtime
                except OSError:
                    continue
                candidates.append((mtime, cat, p))

    candidates.sort(key=lambda item: item[0], reverse=True)
    items = []
    for mtime, cat, p in candidates[:limit]:
        preview = ""
        try:
            in_frontmatter = False
            for idx, line in enumerate(p.read_text(encoding="utf-8", errors="ignore").splitlines()):
                s = line.strip()
                if idx == 0 and s == "---":
                    in_frontmatter = True
                    continue
                if in_frontmatter:
                    if s == "---":
                        in_frontmatter = False
                    continue
                if s and not s.startswith("#") and not s.startswith("---"):
                    preview = s[:180]
                    break
        except OSError:
            pass
        items.append({
            "path": p.relative_to(DEFAULT_VAULT_ROOT).as_posix(),
            "category": cat,
            "title": p.stem,
            "updated_at": datetime.fromtimestamp(mtime).strftime("%Y-%m-%d %H:%M:%S"),
            "preview": preview,
        })

    return {
        "category": cat_filter or "ALL_ACTIVE",
        "total": len(items),
        "cards": items,
    }


def _capture_inbox(
    title: str,
    content: str,
    source: str = "AI对话沉淀",
    category: str = DEFAULT_CATEGORY,
    subdir: str = "",
    tags: list[str] | None = None,
) -> dict[str, Any]:
    title = (title or "").strip()
    content = (content or "").strip()
    if not title or not content:
        raise ValueError("title 和 content 均不能为空")
    cat, target_dir = _resolve_write_dir(category, subdir)
    today = datetime.now().strftime("%Y-%m-%d")
    tag_list = [str(t).strip() for t in (tags or []) if str(t).strip()][:12] or ["inbox", "日常沉淀"]
    tags_yaml = "\n".join(f"  - {_q(t)}" for t in tag_list)

    doc = (
        "---\n"
        f"title: {_q(title)}\n"
        f"source: {_q(source or 'AI对话沉淀')}\n"
        'source_type: "inbox_capture"\n'
        f"category: {_q(cat)}\n"
        'status: "inbox"\n'
        'verify: "pending"\n'
        'verified_at: ""\n'
        f"date: {_q(today)}\n"
        f"updated: {_q(today)}\n"
        "tags:\n"
        f"{tags_yaml}\n"
        "---\n\n"
        f"# {title}\n\n"
        f"{content}\n"
    )
    stem = f"{today}-{_safe_slug(title)}"
    created = _create_unique_markdown(target_dir, stem, doc)
    rel_created = created.relative_to(DEFAULT_VAULT_ROOT).as_posix()
    return {
        "ok": True,
        "action": "created_new_only",
        "category": cat,
        "path": rel_created,
        "verify": "pending",
        "note": f"已安全新建至 {rel_created}（未覆盖任何既有文件），请按需同步至 MEMORY_INDEX.md。",
    }


def _save_card(
    title: str,
    one_liner: str,
    details: str,
    source: str = "AI对话沉淀",
    topic: str = "",
    category: str = DEFAULT_CATEGORY,
    subdir: str = "",
    tags: list[str] | None = None,
    caveats: str = "",
) -> dict[str, Any]:
    title = (title or "").strip()
    one_liner = (one_liner or "").strip()
    details = (details or "").strip()
    if not title or not one_liner or not details:
        raise ValueError("title、one_liner 和 details 均不能为空")
    cat, target_dir = _resolve_write_dir(category, subdir)
    today = datetime.now().strftime("%Y-%m-%d")
    tag_list = [str(t).strip() for t in (tags or []) if str(t).strip()][:12] or ["经验卡片", "待审草稿"]
    tags_yaml = "\n".join(f"  - {_q(t)}" for t in tag_list)

    doc = (
        "---\n"
        f"title: {_q(title)}\n"
        f"source: {_q(source or 'AI对话沉淀')}\n"
        'source_type: "card"\n'
        f"topic: {_q(topic)}\n"
        f"category: {_q(cat)}\n"
        'status: "draft"\n'
        'verify: "pending"\n'
        'verified_at: ""\n'
        f"date: {_q(today)}\n"
        f"updated: {_q(today)}\n"
        "tags:\n"
        f"{tags_yaml}\n"
        "---\n\n"
        f"# {title}\n\n"
        "## 一句话结论\n\n"
        f"{one_liner}\n\n"
        "## 详细说明\n\n"
        f"{details}\n\n"
        "## 应用场景 / 注意事项\n\n"
        f"{(caveats or '- 待人工审阅后将 status 改为 active、verify 改为 verified，并同步更新 MEMORY_INDEX.md。').strip()}\n"
    )
    stem = f"{today}-草稿-{_safe_slug(title)}"
    created = _create_unique_markdown(target_dir, stem, doc)
    rel_created = created.relative_to(DEFAULT_VAULT_ROOT).as_posix()
    return {
        "ok": True,
        "action": "created_new_draft_only",
        "category": cat,
        "path": rel_created,
        "status": "draft",
        "verify": "pending",
        "note": f"已按防污染铁律安全新建草稿至 {rel_created}（status: draft, verify: pending；未覆盖任何既有文件）。",
    }


def build_server():
    def list_tools() -> list[dict]:
        ro = types.ToolAnnotations(readOnlyHint=True, destructiveHint=False, idempotentHint=True, openWorldHint=False)
        safe_append = types.ToolAnnotations(readOnlyHint=False, destructiveHint=False, idempotentHint=False, openWorldHint=False)
        return [
            types.Tool(
                name="memory_list_structure",
                description=(
                    "列出本地 AI 记忆库（H:\\AI记忆库）的 MEMORY_INDEX.md 总索引、三大活跃目录"
                    "（01_助手_帖子与文章、02_开发_项目与测试、03_运营_内容与素材）结构与 Markdown 统计"
                    "（只读，严格排除 _credentials/.obsidian，冷封存区 _archive_* 单独标注不混入活跃统计）。"
                ),
                inputSchema={"type": "object", "properties": {}, "additionalProperties": False},
                annotations=ro,
            ),
            types.Tool(
                name="memory_search",
                description=(
                    "在本地 AI 记忆库中按关键词全文检索 Markdown 笔记，默认只检索 MEMORY_INDEX.md 与三大类目录"
                    "（只读，严格排除 _credentials/，默认排除 _archive_* 冷归档；显式传入归档 subdir 可只读溯源）。"
                ),
                inputSchema={
                    "type": "object",
                    "properties": {
                        "query": {"type": "string", "description": "检索关键词，多个词用空格分隔"},
                        "subdir": {
                            "type": "string",
                            "description": (
                                "可选子目录：支持 01/02/03 简写、三大类目录"
                                "（01_助手_帖子与文章、02_开发_项目与测试、03_运营_内容与素材）或其子目录；"
                                "留空默认搜索 MEMORY_INDEX.md 与三大类目录"
                            ),
                        },
                        "limit": {"type": "integer", "description": "返回条数上限（默认 15，最大 50）"},
                    },
                    "required": ["query"],
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="memory_read_note",
                description=(
                    "只读读取本地 AI 记忆库中指定相对路径的笔记或索引内容"
                    "（严格拦截 _credentials/；支持显式路径只读溯源冷归档区）。"
                ),
                inputSchema={
                    "type": "object",
                    "properties": {
                        "path": {
                            "type": "string",
                            "description": "相对于记忆库根目录的文件路径，如 MEMORY_INDEX.md 或 02_开发_项目与测试/本机环境与MCP踩坑/xxx.md",
                        },
                        "start_line": {"type": "integer", "description": "起始行号（默认 1）"},
                        "max_lines": {"type": "integer", "description": "最大读取行数（默认 200，最大 600）"},
                    },
                    "required": ["path"],
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="memory_recent_cards",
                description=(
                    "按最近更新时间列出三大类目录（01_助手_帖子与文章、02_开发_项目与测试、03_运营_内容与素材）"
                    "下的最新 Markdown 文档/卡片清单（只读，排除 _credentials/ 与 _archive_*）。"
                ),
                inputSchema={
                    "type": "object",
                    "properties": {
                        "limit": {"type": "integer", "description": "返回条数上限（默认 20，最大 50）"},
                        "category": {
                            "type": "string",
                            "description": "可选按大类过滤：01 | 02 | 03 或三大类完整目录名（留空列出全部三大类）",
                        },
                    },
                    "additionalProperties": False,
                },
                annotations=ro,
            ),
            types.Tool(
                name="memory_capture_inbox",
                description=(
                    "安全新建一条笔记至指定大类目录（默认 01_助手_帖子与文章/，支持 01/02/03 与可选 subdir；"
                    "仅 exclusive create 绝不覆盖或删除既有文件，自动附带标准 YAML 与 verify: pending，严禁触碰 _credentials/）。"
                ),
                inputSchema={
                    "type": "object",
                    "properties": {
                        "title": {"type": "string", "description": "笔记标题"},
                        "content": {"type": "string", "description": "Markdown 正文内容"},
                        "source": {"type": "string", "description": "来源标识（如 Antigravity / Claude / Codex / 阅读灵感）"},
                        "category": {
                            "type": "string",
                            "description": "目标大类：01 / 02 / 03 或 01_助手_帖子与文章 | 02_开发_项目与测试 | 03_运营_内容与素材（默认 01_助手_帖子与文章，自动兼容旧分类名）",
                        },
                        "subdir": {"type": "string", "description": "可选：大类内部的二级子目录（如 本机环境与MCP踩坑）"},
                        "tags": {"type": "array", "items": {"type": "string"}, "description": "可选标签列表"},
                    },
                    "required": ["title", "content"],
                    "additionalProperties": False,
                },
                annotations=safe_append,
            ),
            types.Tool(
                name="memory_save_card",
                description=(
                    "安全新建一张经验卡片草稿至指定大类目录（默认 01_助手_帖子与文章/，支持 01/02/03 与可选 subdir；"
                    "保留 status: draft, verify: pending 与 exclusive create 安全锁，严禁覆盖或触碰 _credentials/）。"
                ),
                inputSchema={
                    "type": "object",
                    "properties": {
                        "title": {"type": "string", "description": "经验卡片标题"},
                        "one_liner": {"type": "string", "description": "一句话核心结论"},
                        "details": {"type": "string", "description": "详细说明、实测参数或操作步骤"},
                        "source": {"type": "string", "description": "来源会话或工具名"},
                        "topic": {"type": "string", "description": "所属主题"},
                        "category": {
                            "type": "string",
                            "description": "目标大类：01 / 02 / 03 或 01_助手_帖子与文章 | 02_开发_项目与测试 | 03_运营_内容与素材（默认 01_助手_帖子与文章，自动兼容旧分类名）",
                        },
                        "subdir": {"type": "string", "description": "可选：大类内部的二级子目录（如 知识库与AI工作法）"},
                        "tags": {"type": "array", "items": {"type": "string"}, "description": "可选标签列表"},
                        "caveats": {"type": "string", "description": "可选应用场景或避坑注意事项"},
                    },
                    "required": ["title", "one_liner", "details"],
                    "additionalProperties": False,
                },
                annotations=safe_append,
            ),
        ]

    async def call_tool(name: str, arguments: dict[str, Any] | None) -> list:
        args = arguments or {}
        if name == "memory_list_structure":
            result = _list_structure()
        elif name == "memory_search":
            result = _search_vault(args.get("query", ""), args.get("subdir", ""), args.get("limit", 15))
        elif name == "memory_read_note":
            result = _read_note(args.get("path", ""), args.get("start_line", 1), args.get("max_lines", 200))
        elif name == "memory_recent_cards":
            result = _recent_cards(args.get("limit", 20), args.get("category", ""))
        elif name == "memory_capture_inbox":
            result = _capture_inbox(
                title=args.get("title", ""),
                content=args.get("content", ""),
                source=args.get("source", "AI对话沉淀"),
                category=args.get("category", DEFAULT_CATEGORY),
                subdir=args.get("subdir", ""),
                tags=args.get("tags"),
            )
        elif name == "memory_save_card":
            result = _save_card(
                title=args.get("title", ""),
                one_liner=args.get("one_liner", ""),
                details=args.get("details", ""),
                source=args.get("source", "AI对话沉淀"),
                topic=args.get("topic", ""),
                category=args.get("category", DEFAULT_CATEGORY),
                subdir=args.get("subdir", ""),
                tags=args.get("tags"),
                caveats=args.get("caveats", ""),
            )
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
    bootstrap.run(build_server(), "ai-memory")
