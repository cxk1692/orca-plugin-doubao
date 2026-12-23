// Doubao ACP Bridge worker: diagnose, install/repair, rollback, deactivate.
// Runs in Orca's trusted-worker (a plain Node process). It manages only files
// the plugin owns; Orca's profile-state.db is opened READ-ONLY for status, and
// the agentCmdOverrides.kimi wiring is applied by the person in Orca's Settings
// UI (directory policy forbids plugins writing Orca's private databases).
import type { OrcaWorkerApi } from 'orca/worker'
import type { DoubaoAction, DoubaoLoginState, DoubaoStatus, DoubaoUsage } from './protocol'
import { existsSync, readFileSync, statSync, mkdirSync, copyFileSync, readdirSync, renameSync, writeFileSync, rmSync, chmodSync, realpathSync } from 'node:fs'
import { execFile, spawn, type ChildProcessByStdio } from 'node:child_process'
import type { Readable } from 'node:stream'
import { createHash } from 'node:crypto'
import { basename, dirname, isAbsolute, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { homedir } from 'node:os'
import { StringDecoder } from 'node:string_decoder'

const IS_WIN = process.platform === 'win32'
const IS_MAC = process.platform === 'darwin'
const HOME = process.env.HOME ?? homedir()
const LOCALAPPDATA = process.env.LOCALAPPDATA ?? join(process.env.USERPROFILE ?? '', 'AppData', 'Local')
const APPDATA = process.env.APPDATA ?? join(process.env.USERPROFILE ?? '', 'AppData', 'Roaming')

/** Orca's data root: %APPDATA%\orca or ~/Library/Application Support/orca. */
const ORCA_DATA_DIR = IS_WIN ? join(APPDATA, 'orca') : join(HOME, 'Library', 'Application Support', 'orca')
const DOUBAO_HOME = IS_WIN
  ? join(LOCALAPPDATA, 'doubao_cli', 'app', 'current')
  : join(HOME, 'Library', 'Application Support', 'doubao_cli', 'app', 'current')
/** Native Doubao CLI executable. The npm wrapper hangs without a TTY, so never use it. */
const DOUBAO_EXE = process.env.DOUBAO_ACP_CLI_EXE || join(DOUBAO_HOME, IS_WIN ? 'doubao.exe' : 'doubao')
/** Where the shim is installed unless the person points `shimDir` somewhere else. */
const DEFAULT_SHIM_DIR = IS_WIN ? join(LOCALAPPDATA, 'doubao-acp', 'bin') : join(HOME, '.doubao-acp', 'bin')
const SHIM_NAME = IS_WIN ? 'doubao-acp-shim.exe' : 'doubao-acp-shim'
const SHIM_ASSET = join('assets', SHIM_NAME)
/** Orca's directory rejects executables inside the tagged commit, so marketplace installs fetch a pinned release asset. */
type ShimRelease = { url: string; sha256: string }
const SHIM_RELEASES: Record<string, ShimRelease | undefined> = {
  'win32-x64': {
    url: 'https://github.com/maolouis/orca-plugin-doubao/releases/download/v0.4.2/doubao-acp-shim.exe',
    sha256: 'ee5b4fcaed7d021777369295b7b62e203c6a496f9cff8e43e7ff680f3c7daa71'
  },
  'darwin-arm64': {
    url: 'https://github.com/maolouis/orca-plugin-doubao/releases/download/v0.4.2/doubao-acp-shim',
    sha256: '905d3cb6e1e2f741d81c994245d9866b9bd475330db5e4fded31447e3f6eb89c'
  }
}
const EFFORT_NAME = 'doubao-acp-effort.txt'
const ACCOUNT_MODELS_NAME = 'doubao-acp-account-models.json'
const EFFORT_VALUES = ['auto', 'none', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'] as const
const EFFORT_LABELS: Record<string, string> = {
  auto: '自动（不覆盖）',
  none: '无',
  minimal: '最小',
  low: '低',
  medium: '中',
  high: '高',
  xhigh: '极高',
  max: '最高'
}
const BACKUP_ROOT = IS_WIN ? join(LOCALAPPDATA, 'doubao-acp', 'backups') : join(HOME, '.doubao-acp', 'backups')
/** Orca keeps its state under %APPDATA%\orca (a junction on machines that moved it). */
const DB = join(ORCA_DATA_DIR, 'profiles', 'local-default', 'profile-state.db')
/** Cookie header copied from the signed-in Doubao desktop profile. */
const USAGE_COOKIE = IS_WIN ? join(LOCALAPPDATA, 'doubao-acp', 'doubao-cookie.txt') : join(HOME, '.doubao-acp', 'doubao-cookie.txt')
/** Non-secret binding for the legacy plugin-owned authorization. It prevents a
 *  Cookie that succeeded for account A from being replayed after CLI switches
 *  to B. The Cookie itself is never copied into this file. */
const USAGE_BINDING = IS_WIN ? join(LOCALAPPDATA, 'doubao-acp', 'doubao-usage-binding.json') : join(HOME, '.doubao-acp', 'doubao-usage-binding.json')
function usageVaultDir(): string {
  // Per-account archive of cookies the owner explicitly pasted AND that passed
  // passport user_id verification for that exact account. Lets A->B->A restore
  // each account's own quota without replaying account A's cookie on B.
  return join(dirname(USAGE_COOKIE), 'usage-accounts')
}

function usageVaultPath(userId: string): string | null {
  if (!/^\d{1,32}$/.test(userId)) return null
  return join(usageVaultDir(), `${userId}.json`)
}

function readVaultCookieForUser(userId: string): string | null {
  const path = usageVaultPath(userId)
  if (!path) return null
  try {
    const value = JSON.parse(readFileSync(path, 'utf8')) as { userId?: unknown; cookie?: unknown }
    if (value.userId !== userId || typeof value.cookie !== 'string') return null
    const cookie = value.cookie.trim()
    return cookie.length > 10 ? cookie : null
  } catch {
    return null
  }
}

function archiveUsageCookieForUser(userId: string, cookie: string): void {
  const path = usageVaultPath(userId)
  const clean = cookie.trim()
  if (!path || clean.length < 10) return
  try {
    if (readVaultCookieForUser(userId) === clean) return
    mkdirSync(usageVaultDir(), { recursive: true })
    const tmp = `${path}.tmp-${process.pid}-${Date.now()}`
    writeFileSync(tmp, `${JSON.stringify({ userId, cookie: clean, savedAt: Date.now() })}\n`, { encoding: 'utf8', mode: 0o600 })
    renameSync(tmp, path)
  } catch { /* best effort; primary doubao-cookie.txt flow still works */ }
}

const USAGE_BASE = 'https://www.doubao.com'
const USAGE_OFFICIAL_URL = 'https://www.doubao.com/chat/'
const USAGE_OFFICIAL_PATH = '豆包网页或客户端：设置 → 订阅豆包专业版 → 订阅与额度管理'
const USAGE_QUERY =
  '?version_code=20800&language=zh&device_platform=web&doubao_device_platform=web&aid=497858&os=&real_aid=497858&pkg_type=release_version&pc_version=0.1.0&doubao_pc_version=0.1.0&region=&sys_region=&samantha_web=1&web_platform=desktop&use-olympus-account=1'
const TOKEN_NOTE =
  '豆包 ACP 不向 Orca 透出原始 token 数，公开配额接口也只返回“按 token 折算”的点数。面板显示的是点数；要精确 token，需要 CLI/ACP 先暴露 ext.context_window_usage。'

let api: OrcaWorkerApi | null = null
let statusCache: { at: number; status: DoubaoStatus } | null = null
let usageCache: { at: number; userId: string | null; usage: DoubaoUsage } | null = null
let lastAuthUserId: string | null = null
let usageGeneration = 0
let accountChangeObserved = false
let observedAuthUserId: string | null | undefined
let authProbeStarted = 0
let authProbeApplied = 0
let usagePresentationTicket = 0
let usagePresentationQueue: Promise<void> = Promise.resolve()
let identityMonitorBusy = false
let switchSourceUserId: string | null = null
let switchInProgress = false
let loginProcess: ChildProcessByStdio<null, Readable, Readable> | null = null
let loginTimer: ReturnType<typeof setTimeout> | null = null
const loginTimers = new Set<ReturnType<typeof setTimeout>>()
let loginRunId = 0
let loginSequence = 0
let lastPublishedQrName: string | null = null
let authStatusInFlight: Promise<DoubaoStatus['auth']> | null = null
let authVerifyInFlight: Promise<DoubaoStatus['auth']> | null = null

function envMs(name: string, fallback: number, min = 10): number {
  const raw = Number(process.env[name])
  return Number.isFinite(raw) && raw >= min ? Math.floor(raw) : fallback
}

function loginActive(): boolean {
  return switchInProgress || (loginProcess !== null && loginProcess.exitCode === null &&
    (loginState.state === 'starting' || loginState.state === 'qr'))
}

function clearLoginTimers(): void {
  for (const timer of loginTimers) clearTimeout(timer)
  loginTimers.clear()
  if (loginTimer) { clearTimeout(loginTimer); loginTimer = null }
}

function loginTimeout(ms: number, fn: () => void): ReturnType<typeof setTimeout> {
  const timer = setTimeout(() => {
    loginTimers.delete(timer)
    fn()
  }, ms)
  loginTimers.add(timer)
  timer.unref?.()
  return timer
}

function sleepMs(ms: number): Promise<void> {
  return new Promise((resolveWait) => setTimeout(resolveWait, ms))
}
let modelRefreshGeneration = 0
let pendingModelPreference: ModelPreference | null = null
let loginState: DoubaoLoginState = { state: 'idle', message: '尚未开始登录', qrAsset: null, startedAt: null }
/** Timers/handles to release when Orca unloads the worker (deactivate). */
const disposers: Array<() => void> = []

function tail(path: string, lines: number): string[] {
  try {
    const text = readFileSync(path, 'utf8')
    return text.trimEnd().split(/\r?\n/).slice(-lines)
  } catch {
    return []
  }
}

/** Read the end of a possibly huge log without pulling megabytes into memory. */
function tailText(path: string, maxBytes = 128 * 1024): string {
  try {
    const text = readFileSync(path, 'utf8')
    return text.length > maxBytes ? text.slice(-maxBytes) : text
  } catch {
    return ''
  }
}

type Health = DoubaoStatus['health']

/**
 * Turn the bridge's own log into a verdict, so a stall shows up in Orca as a
 * warning/error card instead of a chat that silently sits on "正在发送…".
 */
function bridgeHealth(logPath: string): Health {
  const empty: Health = { state: 'ok', summary: '近 24 小时没有卡顿记录', stalls: 0, timeouts: 0, restarts: 0, last: '' }
  const text = tailText(logPath)
  if (!text.trim()) return empty
  const cutoff = Date.now() - 24 * 3600 * 1000
  let stalls = 0
  let timeouts = 0
  let restarts = 0
  let down = false
  let last = ''
  let lastAt = 0
  for (const line of text.split(/\r?\n/)) {
    if (!line.includes('WATCHDOG')) continue
    // "2026-12-02 13:46:33.908  ..."
    const stamp = /^(\d{4})-(\d{2})-(\d{2}) (\d{2}):(\d{2}):(\d{2})\.(\d{3})/.exec(line)
    if (!stamp) continue
    const at = new Date(
      Number(stamp[1]), Number(stamp[2]) - 1, Number(stamp[3]),
      Number(stamp[4]), Number(stamp[5]), Number(stamp[6]), Number(stamp[7])
    ).getTime()
    if (!Number.isFinite(at) || at < cutoff) continue
    const event = line.slice(24).trim()
    if (event.includes('no output for')) stalls++
    else if (event.includes('aborted stalled request')) timeouts++
    else if (event.includes('child exited') || event.includes('child restarted')) restarts++
    else if (event.includes('bridge down (cli keeps dying')) down = true
    else if (event.includes('bridge recovered')) down = false
    else continue
    if (at >= lastAt) {
      lastAt = at
      last = event
    }
  }
  const recent = lastAt > 0 && lastAt > Date.now() - 30 * 60 * 1000
  if (down) {
    return {
      state: 'error',
      summary: '豆包 CLI 反复启动失败，桥接已暂停自动重启；新消息会直接报错而不是一直等待。',
      stalls, timeouts, restarts, last
    }
  }
  if (timeouts > 0 && recent) {
    return {
      state: 'error',
      summary: `近 30 分钟有 ${timeouts} 次回合因无响应被中止（最近 24 小时 ${timeouts} 次）。`,
      stalls, timeouts, restarts, last
    }
  }
  if (stalls > 0 || restarts > 0) {
    return {
      state: 'warn',
      summary: `近 24 小时：卡顿告警 ${stalls} 次、超时中止 ${timeouts} 次、CLI 重启 ${restarts} 次。卡住时会先弹告警，超时自动中止本回合。`,
      stalls, timeouts, restarts, last
    }
  }
  return { ...empty, state: 'ok', summary: '近 24 小时没有卡顿记录（看门狗在正常监控）' }
}

/** Reasoning effort the panel wrote; the shim re-reads it before every prompt. */
function readEffort(path: string): { current: string; note: string } {
  let raw = ''
  try {
    raw = readFileSync(path, 'utf8').trim().toLowerCase()
  } catch {
    raw = ''
  }
  const current = (EFFORT_VALUES as readonly string[]).includes(raw) ? raw : 'auto'
  return {
    current,
    note: raw && current !== raw ? `文件里是 ${raw}，不是有效档位；已按自动处理` : current === 'auto' ? '不覆盖；新会话使用模型默认档位' : `下一轮将切换到 ${EFFORT_LABELS[current] ?? current}`
  }
}

/** Write the selected effort; the shim applies it before the next prompt without restarting Orca. */
function writeEffort(path: string, effort: string): DoubaoAction {
  const value = String(effort ?? '').trim().toLowerCase()
  if (!(EFFORT_VALUES as readonly string[]).includes(value)) {
    return { ok: false, steps: [`不是有效的思考强度档位：${effort}`] }
  }
  mkdirSync(dirname(path), { recursive: true })
  writeFileSync(path, `${value}\n`, 'utf8')
  return {
    ok: true,
    steps: [
      `思考强度已设为 ${EFFORT_LABELS[value] ?? value}`,
      value === 'auto' ? '不覆盖；使用模型默认档位' : '下一轮对话生效；模型不支持该档位时会退到它支持的最高档'
    ]
  }
}

/** A plugin root is ours only when its manifest says so. */
function isOwnPluginDir(dir: string): boolean {
  try {
    const manifest = JSON.parse(readFileSync(join(dir, 'orca-plugin.json'), 'utf8')) as { id?: string }
    return manifest.id === 'doubao-acp'
  } catch {
    return false
  }
}

/** The plugin's own folder: dirname of this worker file (src/worker.ts), or an installed copy. */
function pluginDir(): string {
  const candidates: string[] = []
  try {
    candidates.push(dirname(dirname(fileURLToPath(import.meta.url))))
  } catch {
    // import.meta is unavailable outside an ES module; fall through.
  }
  candidates.push(process.cwd())
  // Installed plugins live at <orca>/plugins/<key>/<content-hash> with `current`
  // as either a text pointer or a symlink.
  try {
    for (const name of readdirSync(join(ORCA_DATA_DIR, 'plugins'))) {
      const root = join(ORCA_DATA_DIR, 'plugins', name)
      let pointer = ''
      try {
        pointer = readFileSync(join(root, 'current'), 'utf8').trim()
      } catch {
        // `current` is a symlink (or missing); realpath handles the symlink case.
      }
      if (pointer) candidates.push(isAbsolute(pointer) ? pointer : join(root, pointer))
      try {
        candidates.push(realpathSync(join(root, 'current')))
      } catch {
        // No `current` entry.
      }
      candidates.push(root)
    }
  } catch {
    // No plugins folder yet.
  }
  for (const dir of candidates) {
    if (isOwnPluginDir(dir)) return dir
  }
  return candidates[0] ?? ''
}

function pluginVersion(dir = pluginDir()): string {
  try {
    const manifest = JSON.parse(readFileSync(join(dir, 'orca-plugin.json'), 'utf8')) as { version?: string }
    return typeof manifest.version === 'string' ? manifest.version : 'unknown'
  } catch {
    return 'unknown'
  }
}

/** Read-only diagnosis for the official launcher's nlink === 1 invariant.
 *  Hard-link mirrors make its updater report a misleading "runtime invalid".
 *  Inspect only regular files directly in the official runtime root. */
function runtimeHealth(root = DOUBAO_HOME): DoubaoStatus['runtime'] {
  const files = new Set([IS_WIN ? 'doubao.exe' : 'doubao', IS_WIN ? 'update.exe' : 'update'])
  try {
    for (const entry of readdirSync(root, { withFileTypes: true }).slice(0, 512)) {
      if (entry.isFile()) files.add(entry.name)
    }
  } catch {
    // The main CLI status already reports a missing runtime.
  }
  const linked: Array<{ path: string; links: number }> = []
  for (const name of files) {
    const path = join(root, name)
    try {
      const links = statSync(path).nlink
      if (links > 1) linked.push({ path, links })
    } catch {
      // A missing updater is reported by the official launcher; do not invent a
      // second diagnosis here when this plugin cannot repair vendor files.
    }
  }
  return {
    root,
    state: linked.length ? 'hardlinked' : 'ok',
    linked,
    note: linked.length
      ? '官方运行时文件存在额外硬链接；官方更新器会把它判为“运行时程序缺失或无效”。请关闭使用这些链接的会话，只删除你创建的镜像/临时链接目录，再重试官方 CLI；来源不明时请用官方安装器修复，插件不会删除外部文件。'
      : '未在官方 CLI 运行时顶层文件中发现额外硬链接。'
  }
}

async function shimDir(): Promise<string> {
  const configured = api ? ((await api.settings.get('shimDir')) ?? '') : ''
  const dir = String(configured).trim()
  if (dir.length === 0) return DEFAULT_SHIM_DIR
  if (!IS_WIN && (dir === '~' || dir.startsWith('~/'))) return join(HOME, dir.slice(2))
  return dir
}

function shimRelease(): ShimRelease | null {
  const exact = SHIM_RELEASES[`${process.platform}-${process.arch}`]
  if (exact) return exact
  // Any other win32 arch still gets the x64 build (the only Windows asset).
  return IS_WIN ? (SHIM_RELEASES['win32-x64'] ?? null) : null
}

function stripQuotes(value: string): string {
  const trimmed = value.trim()
  return /^".*"$/.test(trimmed) ? trimmed.slice(1, -1) : trimmed
}

/** Compare an override against a shim path: exact after normalisation, or same file name. */
function sameBridgePath(a: string, b: string): boolean {
  const key = (value: string): string => {
    const clean = stripQuotes(value)
    if (IS_WIN) return clean.toLowerCase()
    let normalized = resolve(clean)
    try {
      if (existsSync(normalized)) normalized = realpathSync(normalized)
    } catch {
      // Keep the resolved path.
    }
    return normalized
  }
  if (key(a) === key(b)) return true
  const nameA = basename(stripQuotes(a))
  const nameB = basename(stripQuotes(b))
  return nameA === nameB && nameA.toLowerCase() === SHIM_NAME.toLowerCase()
}

function run(file: string, args: string[], timeoutMs: number): Promise<{ ok: boolean; text: string; stdout: string }> {
  return new Promise((resolve) => {
    execFile(file, args, { encoding: 'utf8', timeout: timeoutMs, windowsHide: true }, (err, stdout, stderr) => {
      const text = `${stdout ?? ''}${stderr ?? ''}`.trim()
      resolve({ ok: !err, text, stdout: stdout ?? '' })
    })
  })
}

type AccountModel = { id: string; name: string; isDefault: boolean }
type ModelPreference = { id: string; name: string }
type AccountModelState = {
  schemaVersion: 1
  userId: string
  fingerprint: string
  selectedModelId: string
  selectedModelName: string
  models: AccountModel[]
  acpModels: {
    currentModelId: string
    availableModels: Array<{ modelId: string; name: string }>
  }
}

function accountModelsPath(dir: string): string {
  return join(dir, ACCOUNT_MODELS_NAME)
}

function readLastModelPreference(dir: string): ModelPreference | null {
  try {
    const [id = '', name = ''] = readFileSync(join(dir, 'doubao-acp-last-model.txt'), 'utf8').trim().split('\t', 2)
    return id ? { id, name: name || id } : null
  } catch {
    return null
  }
}

function readAccountModelState(dir: string): AccountModelState | null {
  try {
    const value = JSON.parse(readFileSync(accountModelsPath(dir), 'utf8')) as Partial<AccountModelState>
    if (value.schemaVersion !== 1 || !value.userId || !value.selectedModelId || !value.fingerprint || !Array.isArray(value.models)) return null
    const models = value.models.filter((item): item is AccountModel => Boolean(item && typeof item.id === 'string' && typeof item.name === 'string'))
    if (!models.some((item) => item.id === value.selectedModelId)) return null
    const selected = models.find((item) => item.id === value.selectedModelId)!
    return {
      schemaVersion: 1,
      userId: value.userId,
      fingerprint: value.fingerprint,
      selectedModelId: value.selectedModelId,
      selectedModelName: value.selectedModelName || selected.name,
      models,
      acpModels: {
        currentModelId: value.selectedModelId,
        availableModels: models.map((item) => ({ modelId: item.id, name: item.name }))
      }
    }
  } catch {
    return null
  }
}

function modelPreference(state: AccountModelState | null): ModelPreference | null {
  return state ? { id: state.selectedModelId, name: state.selectedModelName } : null
}

function writeLastModelPreference(dir: string, pref: ModelPreference): void {
  try {
    mkdirSync(dir, { recursive: true })
    const target = join(dir, 'doubao-acp-last-model.txt')
    const temporary = `${target}.tmp-${process.pid}-${Date.now()}`
    writeFileSync(temporary, `${pref.id}\t${pref.name}\n`, { encoding: 'utf8', mode: 0o600 })
    renameSync(temporary, target)
  } catch { /* best effort */ }
}

function clearAccountModelState(dir: string): void {
  try { rmSync(accountModelsPath(dir), { force: true }) } catch { /* best effort */ }
}

function modelString(value: unknown): string | null {
  if (typeof value !== 'string') return null
  const text = value.trim()
  return text && text.length < 96 && !/[\x00-\x1f"'\\]/.test(text) ? text : null
}

function parseAccountModels(text: string): { models: AccountModel[]; currentId: string | null } {
  // The official CLI writes progress logs to stderr and prints one JSON
  // envelope on stdout: { type: "result", is_error: false, result: { type: "model_list", models: [...] } }.
  // Accept both that envelope and the older flat { models: [...] } shape.
  const trimmed = text.trim()
  const start = trimmed.indexOf('{')
  const lines = trimmed.split(/\r?\n/).map((line) => line.trim()).filter((line) => line.startsWith('{')).reverse()
  const candidatesText = [...lines, trimmed, start > 0 ? trimmed.slice(start) : ''].filter(Boolean)
  let root: Record<string, unknown> | null = null
  for (const candidate of candidatesText) {
    try {
      const parsed: unknown = JSON.parse(candidate)
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) { root = parsed as Record<string, unknown>; break }
    } catch { /* try the next slice */ }
  }
  if (!root) throw new Error('official CLI model list was not valid JSON')
  if (root.is_error === true) throw new Error('official CLI model list failed')
  const result = root.result && typeof root.result === 'object' && !Array.isArray(root.result) ? root.result as Record<string, unknown> : {}
  const data = root.data && typeof root.data === 'object' && !Array.isArray(root.data) ? root.data as Record<string, unknown> : {}
  const candidates = [result.models, root.models, data.models, data.list, root.model_list, root.data]
  const list = candidates.find(Array.isArray)
  if (!Array.isArray(list)) throw new Error('official CLI model list did not contain an array')
  const seen = new Set<string>()
  const models: AccountModel[] = []
  for (const raw of list) {
    if (!raw || typeof raw !== 'object') continue
    const item = raw as Record<string, unknown>
    const id = modelString(item.id ?? item.model_id ?? item.modelId ?? item.value)
    if (!id || seen.has(id)) continue
    const name = modelString(item.name ?? item.display_name ?? item.displayName ?? item.label ?? item.title) ?? id
    seen.add(id)
    models.push({ id, name, isDefault: item.is_default === true || item.isDefault === true || item.default === true || item.current === true })
  }
  if (!models.length) throw new Error('official CLI returned no usable models')
  const currentId = modelString(
    result.current_model_id ?? result.currentModelId ?? result.default_model_id ?? result.defaultModelId ??
    root.current_model_id ?? root.currentModelId ?? root.default_model_id ?? root.defaultModelId ??
    data.current_model_id ?? data.currentModelId ?? data.default_model_id ?? data.defaultModelId
  )
  return { models, currentId }
}

function chooseAccountModel(models: AccountModel[], currentId: string | null, preferred: ModelPreference | null): AccountModel {
  const exact = preferred && models.find((item) => item.id === preferred.id)
  if (exact) return exact
  const byName = preferred?.name ? models.find((item) => item.name.localeCompare(preferred.name, undefined, { sensitivity: 'accent' }) === 0) : undefined
  return byName ?? models.find((item) => item.id === currentId) ?? models.find((item) => item.isDefault) ??
    models.find((item) => /^(auto|automatic|\u81ea\u52a8)$/i.test(item.name)) ?? models[0]
}

function writeAccountModelState(dir: string, userId: string, parsed: ReturnType<typeof parseAccountModels>, preferred: ModelPreference | null): AccountModelState {
  const selected = chooseAccountModel(parsed.models, parsed.currentId, preferred)
  const fingerprint = createHash('sha256')
    .update(JSON.stringify({ userId, selected: selected.id, models: parsed.models.map(({ id, name }) => [id, name]) }))
    .digest('hex')
  const state: AccountModelState = {
    schemaVersion: 1,
    userId,
    fingerprint,
    selectedModelId: selected.id,
    selectedModelName: selected.name,
    models: parsed.models,
    acpModels: {
      currentModelId: selected.id,
      availableModels: parsed.models.map((item) => ({ modelId: item.id, name: item.name }))
    }
  }
  mkdirSync(dir, { recursive: true })
  const target = accountModelsPath(dir)
  const temporary = `${target}.tmp-${process.pid}-${Date.now()}`
  writeFileSync(temporary, `${JSON.stringify(state)}\n`, { encoding: 'utf8', mode: 0o600 })
  renameSync(temporary, target)
  // Keep the shim's remembered marker rebased to THIS account's real model ID
  // instead of leaving the previous account's raw model ID on disk.
  writeLastModelPreference(dir, { id: selected.id, name: selected.name })
  return state
}

async function refreshAccountModels(userId: string, generation: number, preferred = pendingModelPreference): Promise<AccountModelState | null> {
  const dir = await shimDir()
  if (!userId) {
    if (generation === modelRefreshGeneration) clearAccountModelState(dir)
    return null
  }
  const prior = readAccountModelState(dir)
  const lastPref = readLastModelPreference(dir)
  // Never leave a previous account's snapshot on disk while model list runs:
  // shims starting in this window must not serve account A's catalog to B.
  if (prior && prior.userId !== userId) clearAccountModelState(dir)
  const result = await run(DOUBAO_EXE, ['model', 'list', '--json'], 60000)
  if (generation !== modelRefreshGeneration) return null
  const auth = await readAuth(false)
  if (generation !== modelRefreshGeneration) return null
  if (auth.state !== 'ok' || auth.userId !== userId || !result.ok) {
    clearAccountModelState(dir)
    return null
  }
  try {
    const state = writeAccountModelState(
      dir,
      userId,
      parseAccountModels(result.stdout.trim() || result.text),
      preferred ?? lastPref ?? modelPreference(readAccountModelState(dir))
    )
    pendingModelPreference = null
    return state
  } catch {
    clearAccountModelState(dir)
    return null
  }
}

async function refreshModelsForObservation(observation: AuthObservation): Promise<void> {
  if (!observation.transitioned) return
  const dir = await shimDir()
  const previous = readAccountModelState(dir)
  pendingModelPreference = readLastModelPreference(dir) ?? modelPreference(previous)
  const generation = ++modelRefreshGeneration
  if (observation.verifiedUserId) await refreshAccountModels(observation.verifiedUserId, generation)
  else clearAccountModelState(dir)
}

function readAuth(verify = false): Promise<DoubaoStatus['auth']> {
  if (verify) {
    if (!authVerifyInFlight) {
      authVerifyInFlight = readAuthOnce(true).finally(() => { authVerifyInFlight = null })
    }
    return authVerifyInFlight
  }
  if (!authStatusInFlight) {
    authStatusInFlight = readAuthOnce(false).finally(() => { authStatusInFlight = null })
  }
  return authStatusInFlight
}

async function readAuthOnce(verify: boolean): Promise<DoubaoStatus['auth']> {
  if (!existsSync(DOUBAO_EXE)) return { state: 'failed', detail: `未找到 ${basename(DOUBAO_EXE)}`, userId: null }
  // Official ServiceIPC discovery budget is 30 s; a shorter exec timeout kills
  // clients mid-discovery and causes more backend respawns.
  const result = await run(DOUBAO_EXE, verify ? ['auth', 'status', '--verify'] : ['auth', 'status'], envMs('DOUBAO_ACP_AUTH_TIMEOUT_MS', 35000, 100))
  const text = result.text.replace(/\s+/g, ' ').slice(0, 600)
  const denied = /未登录|尚未登录|已退出登录|退出登录|登录凭据.*已失效|登录信息.*已失效|未找到通过验证的账号会话|登录已过期|登录状态已失效|not\s+logged\s+in|logged\s+out|expired/i.test(result.text)
  const transient = /conflict|复核|无法确认登录状态|稍后重试|服务正在停止|连接共享服务超时|共享服务|登录服务暂时不可用|设备注册服务|身份验证服务|无法连接登录服务|正被其他|进程使用|等待该进程退出|登录会话服务|登录会话初始化失败|无法建立登录会话|超时|timeout/i.test(result.text)
  const ok = result.ok && !denied && /登录成功|已通过验证|logged\s+in/i.test(result.text)
  const userId = /(?:用户\s*ID|User\s*ID)\s*[：:]\s*([0-9]+)/i.exec(result.text)?.[1] ?? null
  return {
    state: ok ? 'ok' : (!denied && transient ? 'unknown' : 'failed'),
    detail: text || (result.ok ? '无输出' : '命令执行失败'),
    userId: ok ? userId : null
  }
}

type AuthObservation = {
  verifiedUserId: string | null
  transitioned: boolean
}

function observeAuth(auth: DoubaoStatus['auth']): AuthObservation {
  // `unknown` is a transient probe failure (conflict/timeout while the shared
  // service restarts), NOT proof of logout or an account switch. Keep the last
  // known identity so transient errors never trigger quota/model churn.
  if (auth.state === 'unknown') {
    return { verifiedUserId: observedAuthUserId ?? null, transitioned: false }
  }
  const verifiedUserId = auth.state === 'ok' && auth.userId ? auth.userId : null
  const previous = observedAuthUserId
  const accountChanged = Boolean(lastAuthUserId && verifiedUserId && lastAuthUserId !== verifiedUserId)
  const transitioned = previous === undefined ? verifiedUserId === null : previous !== verifiedUserId

  if (transitioned) {
    statusCache = null
    usageCache = null
    usageGeneration++
  }
  if (accountChanged) accountChangeObserved = true
  observedAuthUserId = verifiedUserId
  if (verifiedUserId) lastAuthUserId = verifiedUserId

  if (transitioned) {
    void withdrawUsageDisplay(auth)
  }
  return { verifiedUserId, transitioned }
}

async function currentActiveAuth(verify = false) {
  // A slow CLI process may finish after a later probe observed a switch.
  for (;;) {
    const sequence = ++authProbeStarted
    const auth = await readAuth(verify)
    if (sequence < authProbeApplied) continue
    authProbeApplied = sequence
    const observation = observeAuth(auth)
    return { auth, observation, generation: usageGeneration }
  }
}

async function readBridge(shimPath: string, dbPath: string = DB): Promise<DoubaoStatus['bridge']> {
  const dir = dirname(shimPath)
  const modelState = readAccountModelState(dir)
  const pref = readLastModelPreference(dir)
  const matched = pref ? modelState?.models.find((m) => m.id === pref.id || (pref.name !== '' && m.name === pref.name)) : undefined
  const targetModelId = matched?.id ?? modelState?.selectedModelId ?? null
  const targetModelName = matched?.name ?? (modelState?.models.find((m) => m.id === targetModelId)?.name ?? null)
  const base = {
    dbPath,
    dbExists: existsSync(dbPath),
    override: null as string | null,
    active: false,
    note: '',
    targetModelId: targetModelId ?? null,
    targetModelName: targetModelName ?? null
  }
  if (!base.dbExists) return { ...base, note: '未找到 Orca 的 profile-state.db' }
  try {
    const { DatabaseSync } = await import('node:sqlite')
    const db = new DatabaseSync(dbPath, { readOnly: true })
    try {
      const row = db.prepare("select payload from profile_state_documents where domain='settings'").get() as
        | { payload: string }
        | undefined
      if (!row) return { ...base, note: 'Orca 设置记录缺失' }
      const settings = JSON.parse(row.payload) as { agentCmdOverrides?: Record<string, string> }
      const override = settings.agentCmdOverrides?.kimi ?? null
      const active = override !== null && sameBridgePath(override, shimPath)
      return {
        ...base,
        override,
        active,
        note: override === null ? 'Kimi 槽位尚未接管' : active ? '已接管 Kimi 启动位' : `Kimi 槽位指向别处：${override}`
      }
    } finally {
      db.close()
    }
  } catch (error) {
    return { ...base, note: `Could not read Orca settings: ${error instanceof Error ? error.message : String(error)}` }
  }
}

async function buildStatus(force = false): Promise<DoubaoStatus> {
  if (!force && statusCache && Date.now() - statusCache.at < 30000) return statusCache.status
  const dir = pluginDir()
  const shim = join(await shimDir(), SHIM_NAME)
  const shimLog = join(dirname(shim), 'logs', 'shim.log')
  const effortPath = join(dirname(shim), EFFORT_NAME)

  const cliExists = existsSync(DOUBAO_EXE)
  // Local check, not --verify: the online verify call occasionally answers
  // `conflict` when another process checks at the same time.
  const authProbe = await currentActiveAuth(false)
  const auth = authProbe.auth
  if (loginActive()) {
    // Never run model list / extra probes against the CLI mid-login: the
    // official login flow owns the service during account switching.
  } else if (authProbe.observation.transitioned) {
    await refreshModelsForObservation(authProbe.observation)
  } else if (authProbe.observation.verifiedUserId) {
    const saved = readAccountModelState(await shimDir())
    if (force || saved?.userId !== authProbe.observation.verifiedUserId) {
      const generation = ++modelRefreshGeneration
      await refreshAccountModels(authProbe.observation.verifiedUserId, generation)
    }
  }
  if (authProbe.observation.transitioned && authProbe.observation.verifiedUserId && !loginActive()) {
    void pushUsageStatus(true).catch(() => undefined)
  }

  const shimExists = existsSync(shim)
  let bytes = 0
  if (shimExists) {
    try {
      bytes = statSync(shim).size
    } catch {
      bytes = 0
    }
  }
  const effort = readEffort(effortPath)

  const built: DoubaoStatus = {
    checkedAt: Date.now(),
    env: {
      cwd: process.cwd(),
      node: process.version,
      platform: process.platform,
      arch: process.arch,
      pluginVersion: pluginVersion(dir),
      pluginDir: dir,
      shimDir: dirname(shim)
    },
    cli: { path: DOUBAO_EXE, exists: cliExists },
    runtime: runtimeHealth(),
    auth,
    shim: { path: shim, exists: shimExists, bytes, bundled: existsSync(join(dir, SHIM_ASSET)) },
    bridge: await readBridge(shim),
    effort: { current: effort.current, path: effortPath, note: effort.note },
    shimLog: { path: shimLog, exists: existsSync(shimLog), tail: tail(shimLog, 6) },
    health: bridgeHealth(shimLog)
  }
  statusCache = { at: Date.now(), status: built }
  return built
}

function amount(value: unknown): number {
  const n = Number(String(value ?? '').replace(/[^0-9.-]/g, ''))
  return Number.isFinite(n) ? n : 0
}

/** Local calendar date, so the chart's day boundaries match the person's clock. */
function dayKey(at: number): string {
  const d = new Date(at)
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`
}

function compact(value: number): string {
  if (value >= 10000) return `${(value / 10000).toFixed(1)}w`
  if (value >= 1000) return `${(value / 1000).toFixed(1)}k`
  return String(Math.round(value * 10) / 10)
}

function emptyUsage(error: string, state: DoubaoUsage['state'] = 'failed'): DoubaoUsage {
  return {
    checkedAt: Date.now(),
    ok: false,
    state,
    error,
    officialUrl: USAGE_OFFICIAL_URL,
    officialPath: USAGE_OFFICIAL_PATH,
    quota: {
      remaining: 0,
      packageRemaining: 0,
      giftRemaining: 0,
      packageTotal: 0,
      packageUsed: 0,
      packageUsedPercent: 0,
      plan: '',
      resetAt: null,
      buckets: []
    },
    spend: { points: 0, entries: 0, from: null, to: null, hasMore: false, today: 0, todayByModel: [], daily: [], peak: 0, recent: [], byModel: [], bySource: [] },
    tokenNote: TOKEN_NOTE
  }
}

async function postUsage(path: string, body: unknown, cookie: string): Promise<any> {
  const response = await fetch(`${USAGE_BASE}${path}${USAGE_QUERY}`, {
    method: 'POST',
    headers: { cookie, 'content-type': 'application/json', 'user-agent': 'Mozilla/5.0' },
    body: JSON.stringify(body),
    signal: AbortSignal.timeout(15000)
  })
  if (!response.ok) throw new Error(`HTTP ${response.status} from ${path}`)
  const json = (await response.json()) as { code?: number; message?: string; msg?: string; data?: any }
  if (json.code !== 0) {
    const text = `${json.message || json.msg || ''}`
    if (/login invalid|not login|未登录|登录.*(失效|过期)|code 8\b/i.test(`${text} ${json.code}`)) {
      let written = '未知'
      try {
        written = statSync(USAGE_COOKIE).mtime.toLocaleString('zh-CN')
      } catch {
        written = '未知'
      }
      throw new Error(`usage_auth_expired: 豆包网页授权已失效（${text || `code ${json.code}`}；本地文件写于 ${written}）`)
    }
    throw new Error(`code ${json.code ?? '?'}: ${text || '请求失败'}`)
  }
  return json.data
}

type UsageBinding = { schema: 1; cliUserId: string; cookieSha256: string }

function readUsageBinding(): UsageBinding | null {
  try {
    const value = JSON.parse(readFileSync(USAGE_BINDING, 'utf8')) as Partial<UsageBinding>
    if (value.schema !== 1 || !/^\d+$/.test(value.cliUserId ?? '') || !/^[0-9a-f]{64}$/.test(value.cookieSha256 ?? '')) return null
    return value as UsageBinding
  } catch {
    return null
  }
}

function writeUsageBinding(cliUserId: string, cookieSha256: string): void {
  const tmp = `${USAGE_BINDING}.tmp-${process.pid}`
  mkdirSync(dirname(USAGE_BINDING), { recursive: true })
  writeFileSync(tmp, `${JSON.stringify({ schema: 1, cliUserId, cookieSha256 })}\n`, 'utf8')
  renameSync(tmp, USAGE_BINDING)
}

function overviewUserId(overview: any): string | null {
  const candidates = [
    overview?.user_id,
    overview?.user?.user_id,
    overview?.account?.user_id,
    overview?.current_user?.user_id
  ]
  for (const value of candidates) {
    const text = String(value ?? '')
    if (/^\d+$/.test(text)) return text
  }
  return null
}

const ACCOUNT_INFO_URL =
  'https://accounts.doubao.com/passport/account/info/v2/?aid=497858&device_platform=web&account_sdk_source=web&language=zh'

/**
 * The quota overview/timeline payloads do NOT contain the account's user_id.
 * Verify cookie ownership against Doubao's official account-info endpoint and
 * read ONLY `user_id` — never log, store or return any other profile field.
 */
async function cookieAccountId(cookie: string): Promise<{ userId: string | null; error?: string; expired?: boolean }> {
  try {
    const response = await fetch(ACCOUNT_INFO_URL, {
      method: 'GET',
      headers: {
        cookie,
        'user-agent': 'Mozilla/5.0',
        referer: 'https://www.doubao.com/',
        origin: 'https://www.doubao.com'
      },
      signal: AbortSignal.timeout(15000)
    })
    if (!response.ok) return { userId: null, error: `账号身份接口返回 HTTP ${response.status}` }
    const json = (await response.json()) as {
      message?: string
      error_code?: number
      data?: { user_id?: unknown; user_id_str?: unknown } | null
    }
    const raw = json?.data?.user_id_str ?? json?.data?.user_id
    const userId = raw === undefined || raw === null ? '' : String(raw).trim()
    if (/^\d+$/.test(userId)) return { userId }
    if (json?.message === 'success' && !json?.error_code) {
      return { userId: null, error: '账号身份接口未返回可核对的用户 ID', expired: true }
    }
    return { userId: null, error: `Cookie 未处于已登录状态（${json?.message || `code ${json?.error_code ?? '?'}`}）`, expired: true }
  } catch (error) {
    return { userId: null, error: `账号身份核对失败：${error instanceof Error ? error.message : String(error)}` }
  }
}

function normalizeCookieInput(raw: string): string {
  let text = raw.trim()
  if (/[\r\n]/.test(text)) {
    const line = text.split(/\r?\n/).map((item) => item.trim()).find((item) => /^cookie\s*:/i.test(item))
    if (line) text = line.replace(/^cookie\s*:/i, '').trim()
  }
  if (/^cookie\s*:/i.test(text)) text = text.replace(/^cookie\s*:/i, '').trim()
  return text.replace(/^"|"$/g, '').trim()
}

/** Explicit user action: bind a pasted web Cookie to the current CLI account. */
async function setUsageCookie(rawCookie: string): Promise<DoubaoUsage> {
  const cookie = normalizeCookieInput(typeof rawCookie === 'string' ? rawCookie : '')
  if (!cookie || cookie.length > 32768 || /[\r\n]/.test(cookie) || !cookie.includes('=')) {
    return emptyUsage('请输入有效的 Cookie 字符串（形如 sessionid=...，不要包含换行或其他请求头）。Cookie 未写入。', 'unavailable')
  }
  const { auth } = await currentActiveAuth(false)
  if (auth.state !== 'ok' || !auth.userId) {
    return emptyUsage(
      auth.state === 'failed'
        ? '豆包 CLI 尚未登录，请先登录 CLI 后再绑定网页额度 Cookie；Cookie 未写入。'
        : `暂时无法确认 CLI 当前账号（${auth.detail}），为避免绑定错账号未写入 Cookie。请稍后重试。`,
      auth.state === 'failed' ? 'unauthorized' : 'unavailable'
    )
  }
  const check = await cookieAccountId(cookie)
  if (!check.userId || check.userId !== auth.userId) {
    return emptyUsage(
      check.userId
        ? `该 Cookie 属于账号 ${check.userId}，与当前 CLI 用户 ${auth.userId} 不一致，已拒绝保存以避免跨号串显。请在浏览器登录与当前 CLI 相同的豆包账号后复制 Cookie。`
        : `该 Cookie 未能通过豆包官方账号核对（${check.error ?? '已失效'}），未保存。请确认浏览器已登录豆包网页后重新复制完整 Cookie。`,
      'unavailable'
    )
  }
  const cookieSha256 = createHash('sha256').update(cookie).digest('hex')
  mkdirSync(dirname(USAGE_COOKIE), { recursive: true })
  const tmp = `${USAGE_COOKIE}.tmp-${process.pid}-${Date.now()}`
  writeFileSync(tmp, `${cookie}\n`, { encoding: 'utf8', mode: 0o600 })
  renameSync(tmp, USAGE_COOKIE)
  writeUsageBinding(auth.userId, cookieSha256)
  archiveUsageCookieForUser(auth.userId, cookie)
  usageCache = null
  accountChangeObserved = false
  usageGeneration++
  return pushUsageStatus(true)
}

function staleUsage(): DoubaoUsage {
  return emptyUsage(
    `额度查询期间 CLI 账号发生了变化，已丢弃旧请求结果；旧账号数据没有写入缓存。请在新账号登录稳定后点“重试”。${USAGE_OFFICIAL_PATH}。`,
    'unavailable'
  )
}

function unavailableForAuth(auth: DoubaoStatus['auth'], reason?: string): DoubaoUsage {
  if (reason) return emptyUsage(reason, 'unavailable')
  if (auth.state === 'ok' && auth.userId) {
    return emptyUsage('CLI 账号已变化，旧账号额度已撤下，正在核对额度授权。', 'unavailable')
  }
  if (auth.state === 'ok' && !auth.userId) {
    return emptyUsage(
      `官方 CLI 表示已登录，但没有返回可核对的用户 ID；为避免跨号显示，旧账号额度已撤下。请刷新身份后重试，或使用官方入口：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
  }
  if (auth.state === 'failed') {
    return emptyUsage(`豆包 CLI 尚未登录，旧账号额度已撤下。请先完成登录；${USAGE_OFFICIAL_PATH}。`, 'unauthorized')
  }
  return emptyUsage(`暂时无法确认豆包 CLI 登录身份，旧账号额度已撤下：${auth.detail}`, 'unavailable')
}

function queueUsagePresentation(usage: DoubaoUsage, ticket: number): Promise<void> {
  usagePresentationQueue = usagePresentationQueue
    .catch(() => undefined)
    .then(async () => {
      if (!api || ticket !== usagePresentationTicket) return
      const text = usage.ok ? `豆包 ${compact(usage.quota.remaining)}` : '豆包 —'
      const tone = usage.ok ? (usage.quota.packageUsedPercent >= 95 ? 'danger' : usage.quota.packageUsedPercent >= 80 ? 'warning' : 'success') : 'neutral'
      const tooltip = usage.ok
        ? `豆包额度：剩余 ${usage.quota.remaining.toLocaleString()}（${usage.quota.plan}）；套餐 ${usage.quota.packageUsed.toLocaleString()}/${usage.quota.packageTotal.toLocaleString()}（已用 ${Math.round(usage.quota.packageUsedPercent)}%）；赠送剩余 ${usage.quota.giftRemaining.toLocaleString()}；今日 ${usage.spend.today.toFixed(2)} 点`
        : `豆包额度不可用：${usage.error ?? '未知错误'}`
      await api.host.call('statusBar.update', { id: 'doubao-quota', text, tone, tooltip }).catch(() => undefined)
      if (!api || ticket !== usagePresentationTicket) return
      try {
        api.panels.post('doubao.usageChanged', usage)
      } catch {
        // The panel may be closed; the status bar update is still useful.
      }
    })
  return usagePresentationQueue
}

async function withdrawUsageDisplay(auth: DoubaoStatus['auth'], reason?: string): Promise<DoubaoUsage> {
  usageCache = null
  const usage = unavailableForAuth(auth, reason)
  const ticket = ++usagePresentationTicket
  await queueUsagePresentation(usage, ticket)
  return usage
}

/** Read the quota pool and recent point-consuming entries. */
async function buildUsage(force = false, probe?: Awaited<ReturnType<typeof currentActiveAuth>>): Promise<DoubaoUsage> {
  const initialAuth = probe ?? await currentActiveAuth(false)
  const auth = initialAuth.auth
  if (auth.state !== 'ok') {
    const state: DoubaoUsage['state'] = auth.state === 'failed' ? 'unauthorized' : 'failed'
    return emptyUsage(
      auth.state === 'failed'
        ? `豆包 CLI 尚未登录。请先使用面板里的“登录 CLI”；${USAGE_OFFICIAL_PATH}。`
        : `暂时无法确认豆包 CLI 登录状态：${auth.detail}`,
      state
    )
  }
  if (!auth.userId) {
    return emptyUsage(
      `官方 CLI 表示已登录，但没有返回可核对的用户 ID；为避免跨号显示，插件不会调用旧网页授权。请先点“刷新”重试 CLI 校验；仍无 ID 时请使用官方入口：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
  }
  let cookie = ''
  try {
    cookie = readFileSync(USAGE_COOKIE, 'utf8').trim()
  } catch {
    cookie = ''
  }
  const binding = readUsageBinding()
  let fromVault = false
  if (!cookie && !binding) {
    const vaultCookie = readVaultCookieForUser(auth.userId)
    if (vaultCookie) {
      cookie = vaultCookie
      fromVault = true
    }
  }
  if (!cookie) {
    const usage = emptyUsage(
      `当前账号尚未绑定网页额度授权 Cookie。官方 CLI 无机器可读额度命令；换号后可在下方“更新额度授权 Cookie”粘贴当前账号（用户 ${auth.userId}）的网页 Cookie（保存后切回会自动恢复本账号授权）。${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
    usageCache = null
    return usage
  }

  const cookieSha256 = createHash('sha256').update(cookie).digest('hex')
  if (!fromVault && binding && binding.cliUserId !== auth.userId) {
    // Cross-account switch: try THIS account's own previously verified cookie slot.
    const vaultCookie = readVaultCookieForUser(auth.userId)
    if (vaultCookie) {
      cookie = vaultCookie
      fromVault = true
    } else {
      usageCache = null
      return emptyUsage(
        `插件自有的旧网页授权已绑定到另一个已验证 CLI 账号（用户 ${binding.cliUserId}），不会跨号复用。当前官方 CLI 没有提供机器可读额度授权；请在下方“更新额度授权 Cookie”绑定当前用户 ${auth.userId} 的网页 Cookie（绑定一次后切回可自动恢复），切回用户 ${binding.cliUserId} 点“重试”也可自动恢复：${USAGE_OFFICIAL_PATH}。`,
        'unavailable'
      )
    }
  }
  const effectiveSha = createHash('sha256').update(cookie).digest('hex')
  if (!fromVault && binding && binding.cookieSha256 !== effectiveSha) {
    usageCache = null
    return emptyUsage(
      `旧网页授权已绑定用户 ${binding.cliUserId}，但授权文件指纹已变化，不会跨号复用或自动继承旧绑定。请通过“更新额度授权 Cookie”重新核对绑定。`,
      'unavailable'
    )
  }
  if (!binding && accountChangeObserved) {
    // The cookie is unbound, so verify its owner via passport below instead of
    // relying on an in-memory heuristic that blocks recovery after a switch.
  }

  if (!force && binding && usageCache && usageCache.userId === auth.userId &&
      Date.now() - usageCache.at < 5 * 60 * 1000) return usageCache.usage
  // A newer refresh supersedes even a same-user response still in flight.
  usageCache = null
  const requestGeneration = ++usageGeneration
  const requestUserId = auth.userId

  try {
    const cookieCheck = await cookieAccountId(cookie)
    if (requestGeneration !== usageGeneration) return staleUsage()
    if (!cookieCheck.userId) {
      usageCache = null
      return emptyUsage(
        `无法核对插件网页授权所属账号（${cookieCheck.error ?? '未知原因'}），为避免跨号显示已丢弃本次额度。若 Cookie 已过期或刚换号，请在下方“更新额度授权 Cookie”粘贴当前账号的网页 Cookie；${USAGE_OFFICIAL_PATH}。`,
        'unavailable'
      )
    }
    if (cookieCheck.userId !== requestUserId) {
      usageCache = null
      return emptyUsage(
        `额度网页授权属于用户 ${cookieCheck.userId}，与当前已验证 CLI 用户 ${requestUserId} 不一致（另一个已验证 CLI 账号），旧账号额度已撤下且不会跨号复用。若刚换号，请用下方“更新额度授权 Cookie”绑定当前账号的网页 Cookie；${USAGE_OFFICIAL_PATH}。`,
        'unavailable'
      )
    }
    archiveUsageCookieForUser(requestUserId, cookie)
    const overview = await postUsage('/alice/commerce/sale/subscription/overview/', {}, cookie)
    if (requestGeneration !== usageGeneration) return staleUsage()
    const overviewId = overviewUserId(overview)
    if (overviewId && overviewId !== requestUserId) {
      usageCache = null
      return emptyUsage(
        `额度接口返回的用户 ${overviewId} 与当前已验证 CLI 用户 ${requestUserId} 不一致（另一个已验证 CLI 账号），旧账号响应已丢弃且不会跨号复用。`,
        'unavailable'
      )
    }
    const timelineEntries: any[] = []
    let cursor: string | null = null
    let timeline: any = null
    for (let page = 0; page < 6; page++) {
      if (usageGeneration !== requestGeneration) return staleUsage()
      const body: Record<string, unknown> = { category: 7, page_size: 50 }
      if (cursor) body.cursor = cursor
      timeline = await postUsage('/alice/commerce/usage/timeline/', body, cookie)
      const batch = Array.isArray(timeline?.entries) ? timeline.entries : []
      timelineEntries.push(...batch)
      cursor = typeof timeline?.next_cursor === 'string' && timeline.next_cursor ? timeline.next_cursor : null
      if (!timeline?.has_more || !cursor || batch.length === 0) break
    }
    const q = overview?.quota_balance_overview ?? {}
    const summaries = Array.isArray(q.summaries) ? q.summaries : []
    const topItems = Array.isArray(q.top_items) ? q.top_items : []
    // Some accounts (personal subscription / standard plan) leave quota_balance_overview
    // empty and send quotas as package_entitlement_groups[].entitlements[] instead.
    const pkgEntitlements: any[] = []
    for (const group of Array.isArray(overview?.package_entitlement_groups) ? overview.package_entitlement_groups : []) {
      for (const item of Array.isArray(group?.entitlements) ? group.entitlements : []) pkgEntitlements.push(item)
    }
    if (topItems.length === 0) {
      for (const item of pkgEntitlements) {
        topItems.push({
          display_name: item?.display?.title ?? item?.display?.product_name ?? '套餐',
          total_amount: item?.total_amount,
          used_amount: item?.used_amount,
          used_percent: item?.total_used_percent,
          end_time: item?.end_time
        })
      }
    }
    if (summaries.length === 0) {
      for (const item of pkgEntitlements) {
        const total = amount(item?.total_amount)
        const used = amount(item?.used_amount)
        summaries.push({
          category: item?.is_gift ? 3 : 1,
          remaining_amount: String(Math.max(0, total - used)),
          title: String(item?.display?.title ?? '套餐')
        })
      }
    }
    type QuotaBucket = { name: string; total: number; used: number; percent: number; endAt: number | null }
    const buckets: QuotaBucket[] = topItems.map((item: any) => ({
      name: String(item.display_name ?? item.title ?? 'Quota'),
      total: amount(item.total_amount),
      used: amount(item.used_amount),
      percent: Number(item.used_percent) || 0,
      endAt: Number(item.end_time) || null
    }))
    const packageBucket: QuotaBucket | null =
      buckets.find((b: QuotaBucket) => b.name.includes('标准套餐')) ??
      buckets.reduce((best: QuotaBucket | null, b: QuotaBucket) => (!best || b.total > best.total ? b : best), null)
    const packageRemaining = summaries
      .filter((s: any) => Number(s.category) === 1)
      .reduce((sum: number, s: any) => sum + amount(s.remaining_amount), 0)
    const giftRemaining = summaries
      .filter((s: any) => Number(s.category) === 3)
      .reduce((sum: number, s: any) => sum + amount(s.remaining_amount), 0)
    const entries = timelineEntries
      .map((entry: any) => entry?.usage)
      .filter(Boolean)
      .map((usage: any) => ({
        name: String(usage.display_name ?? ''),
        model: String(usage.model_display_name ?? '—'),
        source: String(usage.quota_source?.display_name ?? '—'),
        points: amount(usage.quota_source?.display_text),
        at: Number(usage.occurred_at_ms) || 0
      }))
    const byModelMap = new Map<string, number>()
    const bySourceMap = new Map<string, number>()
    for (const entry of entries) {
      byModelMap.set(entry.model, (byModelMap.get(entry.model) ?? 0) + entry.points)
      bySourceMap.set(entry.source, (bySourceMap.get(entry.source) ?? 0) + entry.points)
    }
    const dayStart = new Date()
    dayStart.setHours(0, 0, 0, 0)
    const todayEntries = entries.filter((entry: { at: number }) => entry.at >= dayStart.getTime())
    const today = todayEntries.reduce((sum: number, entry: { points: number }) => sum + entry.points, 0)
    const todayByModelMap = new Map<string, number>()
    for (const entry of todayEntries) {
      todayByModelMap.set(entry.model, (todayByModelMap.get(entry.model) ?? 0) + entry.points)
    }
    const dailyMap = new Map<string, number>()
    for (const entry of entries) {
      if (entry.at <= 0) continue
      const key = dayKey(entry.at)
      dailyMap.set(key, (dailyMap.get(key) ?? 0) + entry.points)
    }
    const daily: Array<{ date: string; points: number }> = []
    for (let offset = 29; offset >= 0; offset--) {
      const d = new Date(dayStart)
      d.setDate(dayStart.getDate() - offset)
      const key = dayKey(d.getTime())
      daily.push({ date: key, points: dailyMap.get(key) ?? 0 })
    }
    const peak = daily.reduce((max: number, day: { points: number }) => Math.max(max, day.points), 0)
    const recent = [...entries]
      .filter((entry: { at: number }) => entry.at > 0)
      .sort((a: { at: number }, b: { at: number }) => b.at - a.at)
      .slice(0, 80)
      .map((entry: { at: number; model: string; points: number }) => ({ at: entry.at, model: entry.model, points: entry.points }))
    const usage: DoubaoUsage = {
      checkedAt: Date.now(),
      ok: true,
      state: buckets.length === 0 && summaries.length === 0 ? 'empty' : 'success',
      officialUrl: USAGE_OFFICIAL_URL,
      officialPath: USAGE_OFFICIAL_PATH,
      quota: {
        // Accounts without total_remaining_amount report quota per package instead.
        remaining: amount(q.total_remaining_amount) || packageRemaining + giftRemaining,
        packageRemaining,
        giftRemaining,
        packageTotal: packageBucket?.total ?? 0,
        packageUsed: packageBucket?.used ?? 0,
        packageUsedPercent: packageBucket?.percent ?? 0,
        plan: String(overview?.current_subscription?.display?.short_name ?? ''),
        resetAt: packageBucket?.endAt ?? null,
        buckets
      },
      spend: {
        points: entries.reduce((sum: number, entry: { points: number }) => sum + entry.points, 0),
        entries: entries.length,
        from: entries.length ? Math.min(...entries.map((entry: { at: number }) => entry.at)) : null,
        to: entries.length ? Math.max(...entries.map((entry: { at: number }) => entry.at)) : null,
        hasMore: Boolean(timeline?.has_more),
        today,
        todayByModel: [...todayByModelMap.entries()]
          .map(([name, points]) => ({ name, points }))
          .sort((a, b) => b.points - a.points),
        daily,
        peak,
        recent,
        byModel: [...byModelMap.entries()]
          .map(([name, points]) => ({ name, points }))
          .sort((a, b) => b.points - a.points),
        bySource: [...bySourceMap.entries()]
          .map(([name, points]) => ({ name, points }))
          .sort((a, b) => b.points - a.points)
      },
      tokenNote: TOKEN_NOTE
    }
    const finalProbe = await currentActiveAuth(false)
    if (api && finalProbe.observation.transitioned && finalProbe.observation.verifiedUserId) {
      void pushUsageStatus(true).catch(() => undefined)
    }
    const finalAuth = finalProbe.auth
    if (
      usageGeneration !== requestGeneration ||
      finalAuth.state !== 'ok' ||
      !requestUserId ||
      finalAuth.userId !== requestUserId
    ) return staleUsage()
    if (fromVault) {
      // Vault cookie was verified for this exact userId via passport + overview;
      // primary doubao-cookie.txt may belong to another account, so never
      // compare against or overwrite the primary file/binding.
      if (readVaultCookieForUser(requestUserId) !== cookie) {
        usageCache = null
        return staleUsage()
      }
    } else {
      try {
        if (readFileSync(USAGE_COOKIE, 'utf8').trim() !== cookie) {
          usageCache = null
          return staleUsage()
        }
      } catch {
        usageCache = null
        return staleUsage()
      }
      writeUsageBinding(requestUserId, createHash('sha256').update(cookie).digest('hex'))
    }
    accountChangeObserved = false
    usageCache = { at: Date.now(), userId: requestUserId, usage }
    return usage
  } catch (error) {
    const detail = error instanceof Error ? error.message : String(error)
    const state: DoubaoUsage['state'] = detail.startsWith('usage_auth_expired:') ? 'expired' : 'failed'
    const usage = emptyUsage(
      state === 'expired'
        ? `${detail.replace(/^usage_auth_expired:\s*/, '')}。请重新登录后通过官方入口确认：${USAGE_OFFICIAL_PATH}。`
        : `额度查询请求失败：${detail}。可改用官方入口：${USAGE_OFFICIAL_PATH}。`,
      state
    )
    // Failures are cached for a minute only, so a refreshed Cookie shows up soon.
    if (requestGeneration !== usageGeneration) return staleUsage()
    usageCache = { at: Date.now() - 4 * 60 * 1000, userId: auth.userId, usage }
    return usage
  }
}

async function pushUsageStatus(force = false): Promise<DoubaoUsage> {
  const probe = await currentActiveAuth(false)
  if (probe.generation !== usageGeneration) return staleUsage()
  const ticket = ++usagePresentationTicket
  const usage = await buildUsage(force, probe)
  await queueUsagePresentation(usage, ticket)
  return ticket === usagePresentationTicket ? usage : staleUsage()
}

/** Directory policy: plugins must not write Orca's private profile-state.db.
 *  The bridge override is therefore applied by the person in Orca's own
 *  Settings UI; we only ever READ the db (read-only) to report status. */
function overrideSnippet(shimExe: string): Record<string, unknown> {
  return {
    manualStep: 'Orca 设置 → Agent 命令覆盖（agentCmdOverrides）→ kimi',
    agentCmdOverrides: { kimi: shimExe },
    note: '插件不再代写 Orca 私有数据库；请在 Orca 设置界面把 kimi 槽位指到上面的 shim 路径。'
  }
}

/** Remove every artifact this plugin owns, and revert any opt-in CLI patch.
 *  Never touches Orca's databases. Only runs for an explicit rollback/uninstall,
 *  never on a plain worker reload (see `deactivate`). */
function cleanupPluginArtifacts(opts: { shimDir?: string } = {}): string[] {
  const removed: string[] = []
  const shimDir = opts.shimDir ?? DEFAULT_SHIM_DIR
  // shim binary + rotated/locked siblings
  try {
    for (const name of readdirSync(shimDir)) {
      if (
        name === SHIM_NAME ||
        name.startsWith(`${SHIM_NAME}.tmp-`) ||
        name.startsWith(`${SHIM_NAME}.old-`) ||
        name.startsWith(`${SHIM_NAME}.running-`) ||
        name.startsWith(`${SHIM_NAME}.before-`)
      ) {
        const p = join(shimDir, name)
        try {
          rmSync(p, { force: true })
          removed.push(p)
        } catch {
          // in use: park it so a later call can finish the job
          try {
            renameSync(p, join(shimDir, `${SHIM_NAME}.running-${Date.now()}`))
            removed.push(`${p} (parked)`)
          } catch { /* leave locked file */ }
        }
      }
    }
  } catch { /* dir absent */ }
  // logs, account fence, effort (lives NEXT TO the exe), legacy authorization
  // and its non-secret account binding, db-backup dir
  for (const p of [
    join(shimDir, 'logs'),
    join(shimDir, 'doubao-acp-account-generation.txt'),
    join(shimDir, EFFORT_NAME),
    USAGE_COOKIE,
    USAGE_BINDING,
    usageVaultDir(),
    join(shimDir, ACCOUNT_MODELS_NAME),
    join(shimDir, 'doubao-acp-last-model.txt'),
    BACKUP_ROOT
  ]) {
    try {
      if (existsSync(p)) {
        rmSync(p, { recursive: true, force: true })
        removed.push(p)
      }
    } catch { /* best effort */ }
  }
  return removed
}

/** Orca's catalog forbids binaries in the tagged tree. The reviewed source pins
 *  each release asset digest; downloading a mutable checksum beside the binary
 *  would not bind it to this plugin commit. */
async function downloadShim(release: ShimRelease): Promise<Uint8Array> {
  const response = await fetch(release.url)
  if (!response.ok) throw new Error(`HTTP ${response.status} from GitHub Releases`)
  const bytes = new Uint8Array(await response.arrayBuffer())
  const hash = createHash('sha256').update(bytes).digest('hex')
  if (hash !== release.sha256) throw new Error(`SHA-256 mismatch: expected ${release.sha256}, got ${hash}`)
  return bytes
}

/** Replace the shim even when an Orca chat still holds the old binary open. */
async function installShim(pluginRoot: string, dest: string): Promise<string[]> {
  const steps: string[] = []
  const asset = join(pluginRoot, SHIM_ASSET)
  const release = shimRelease()
  const tmp = `${dest}.tmp-${process.pid}-${Date.now()}`
  let bytes: Uint8Array | null = null
  let compiled = false
  try {
    if (existsSync(asset)) {
      bytes = readFileSync(asset)
      steps.push(`使用随包 Shim：${asset}`)
    } else if (release) {
      bytes = await downloadShim(release)
      steps.push('已从 GitHub Release 下载 Shim，SHA-256 校验通过')
    } else if (IS_MAC) {
      // No prebuilt darwin asset yet: build the audited source with the local CLT.
      const source = join(pluginRoot, 'shim', 'shim.c')
      if (!existsSync(source)) throw new Error(`未找到预编译 Shim，也没有可编译的源码：${source}`)
      steps.push(`当前平台没有预编译资产，正在用本机 clang 编译：${source}`)
      const result = await run('xcrun', ['clang', '-O2', '-pthread', '-o', tmp, source], 60000)
      if (!result.ok) {
        const tools = await run('xcode-select', ['-p'], 5000)
        const missing = /unable to find utility|command line tools|not a developer tool|xcrun: error/i.test(result.text) || !tools.ok
        throw new Error(
          `编译 Shim 失败：${result.text || 'xcrun clang 未成功退出'}。` +
            (missing ? '未检测到 Xcode Command Line Tools，请先运行 `xcode-select --install`。' : '请确认本机 clang 可用。')
        )
      }
      compiled = true
      steps.push('已用本机 clang 编译 Shim')
    } else {
      throw new Error('当前平台没有配置 Shim Release 资产，也没有可用的本地编译路径。')
    }

    if (IS_WIN) {
      if (!bytes) throw new Error('Shim 内容为空')
      try {
        writeFileSync(dest, bytes)
        steps.push(`已安装 Shim：${dest}`)
      } catch (error) {
        const code = (error as NodeJS.ErrnoException).code
        if (code !== 'EBUSY' && code !== 'EPERM' && code !== 'EACCES') throw error
        const old = `${dest}.old-${Date.now()}`
        renameSync(dest, old)
        writeFileSync(dest, bytes)
        steps.push(`已安装 Shim：${dest}`)
        steps.push(`旧 Shim 正在被占用，已改名到 ${old}。重启 Orca 或开一个新聊天即可使用新桥接。`)
      }
      return steps
    }

    if (!compiled) {
      if (!bytes) throw new Error('Shim 内容为空')
      writeFileSync(tmp, bytes, { mode: 0o755 })
    }
    chmodSync(tmp, 0o755)
    try {
      renameSync(tmp, dest)
    } catch (error) {
      const code = (error as NodeJS.ErrnoException).code
      if (code !== 'ETXTBSY' && code !== 'EBUSY' && code !== 'EPERM' && code !== 'EACCES') throw error
      const old = `${dest}.old-${Date.now()}`
      renameSync(dest, old)
      renameSync(tmp, dest)
      steps.push(`旧 Shim 正在被占用，已改名到 ${old}。重启 Orca 或开一个新聊天即可使用新桥接。`)
    }
    steps.push(`已安装 Shim：${dest}`)
    return steps
  } finally {
    if (!IS_WIN) {
      try {
        rmSync(tmp, { force: true })
      } catch {
        // Already renamed into place.
      }
    }
  }
}

async function patchOverride(next: string | null): Promise<DoubaoAction> {
  const steps: string[] = []
  if (next !== null) {
    mkdirSync(dirname(next), { recursive: true })
    try {
      steps.push(...(await installShim(pluginDir(), next)))
    } catch (error) {
      const release = shimRelease()
      return {
        ok: false,
        steps: [
          ...steps,
          `安装 Shim 失败：${error instanceof Error ? error.message : String(error)}`,
          release
            ? `下载地址：${release.url}`
            : IS_MAC
              ? 'macOS 首次编译需要 Xcode Command Line Tools：xcode-select --install'
              : '当前平台没有可用的预编译 Shim 资产。',
          IS_MAC
            ? '也可以手动执行 xcrun clang -O2 -pthread -o <目标> shim/shim.c 后重新点安装。'
            : '也可以在本地用 gcc 编译 shim/shim.c，放到上方 assets 路径后再点一次安装。'
        ]
      }
    }
  }

  // Directory policy: never write Orca's private profile-state.db.
  if (next === null) {
    const removed = cleanupPluginArtifacts({ shimDir: await shimDir() })
    steps.push(`已清理插件自有产物 ${removed.length} 项（shim/日志/cookie/effort/备份）`)
    steps.push('请在 Orca 设置 → Agent 命令覆盖 中删除 kimi 槽位，重启 Orca 即恢复原版 Kimi CLI')
    return { ok: true, steps, data: { removed } }
  }
  if (/\s/.test(next)) {
    steps.push('注意：安装路径含空格，Orca 的 Agent 命令覆盖可能按空格切分；建议改到不含空格的目录。')
  }
  steps.push(`shim 已安装：${next}`)
  steps.push('请在 Orca 设置 → Agent 命令覆盖（agentCmdOverrides）把 kimi 指向上述路径，然后完全退出并重开 Orca')
  return { ok: true, steps, data: overrideSnippet(next) }
}

const LOGIN_QR_PREFIX = 'doubao-login-qr-'

function loginQrDir(): string {
  return join(pluginDir(), 'assets')
}

function loginQrAssets(): string[] {
  const root = loginQrDir()
  return [join(root, 'doubao-login-qr-a.png'), join(root, 'doubao-login-qr-b.png')]
}

function clearLoginQr(): void {
  lastPublishedQrName = null
  try {
    for (const name of readdirSync(loginQrDir())) {
      if (name.startsWith(LOGIN_QR_PREFIX) && name.toLowerCase().endsWith('.png')) {
        try { rmSync(join(loginQrDir(), name), { force: true }) } catch { /* best effort */ }
      }
    }
  } catch { /* directory not created yet */ }
  for (const path of loginQrAssets()) {
    try { rmSync(path, { force: true }) } catch { /* best effort */ }
  }
}

function stripAnsi(text: string): string {
  // eslint-disable-next-line no-control-regex
  return text.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '')
}

async function fenceAccountSessions(): Promise<void> {
  // Every current-source shim watches this non-secret marker. A changed value
  // makes an old shim close only its own child and exit, forcing a fresh chat.
  const dir = await shimDir()
  const path = join(dir, 'doubao-acp-account-generation.txt')
  const tmp = `${path}.tmp-${process.pid}`
  mkdirSync(dir, { recursive: true })
  writeFileSync(tmp, `${Date.now()}-${process.pid}-${++usageGeneration}\n`, 'utf8')
  renameSync(tmp, path)
  usageCache = null
}

function publishLogin(next: DoubaoLoginState): DoubaoLoginState {
  loginState = next
  try { api?.panels.post('doubao.loginChanged', next) } catch { /* no panel is open */ }
  return next
}

function qrPathFromOutput(rawText: string): string | null {
  const text = stripAnsi(rawText)
  const official: string[] = []
  // Ignore an unterminated last line: on Windows pipes a single QR_IMAGE line
  // can arrive split across chunks, and matching half a path wedges retries.
  const lines = text.split(/\r?\n/)
  const completeLines = text.endsWith('\n') ? lines : lines.slice(0, -1)
  for (const line of completeLines) {
    const match = /^\s*QR_IMAGE=(.+?)\s*$/.exec(line)
    const candidate = match?.[1]?.replace(/^['"]+|['"]+$/g, '')
    if (candidate && candidate.toLowerCase().endsWith('.png')) official.push(candidate)
  }
  const matches = official.length ? official : (text.match(/(?:[A-Za-z]:[\\/]|\/)[^\r\n"'<>]*?\.png/gi) ?? [])
  if (!matches.length) return null
  return matches[matches.length - 1]!.trim().replace(/^['"]+|['"]+$/g, '') || null
}

function publishQr(source: string): string {
  if (!isAbsolute(source) || !existsSync(source)) throw new Error('官方 CLI 返回的二维码路径不可用')
  const bytes = readFileSync(source)
  const signatureOk = bytes.length >= 33 && bytes.length <= 2 * 1024 * 1024 &&
    bytes.subarray(0, 8).equals(Buffer.from([137, 80, 78, 71, 13, 10, 26, 10])) &&
    bytes.subarray(12, 16).toString('latin1') === 'IHDR' &&
    // Official CLI writes the PNG progressively; wait for the IEND trailer so
    // panelImage never receives a half-written image.
    bytes.subarray(Math.max(0, bytes.length - 4096)).includes(Buffer.from('IEND', 'latin1'))
  const width = signatureOk ? bytes.readUInt32BE(16) : 0
  const height = signatureOk ? bytes.readUInt32BE(20) : 0
  if (!signatureOk || width < 1 || width > 4096 || height < 1 || height > 4096) {
    throw new Error('官方 CLI 返回的文件不是完整可解码的 PNG 二维码')
  }
  // Every QR gets a brand-new file name: Orca's <Image> caches by src and would
  // otherwise keep showing a previous account's expired QR (Issue #17).
  const fileName = `${LOGIN_QR_PREFIX}${process.pid}-${++loginSequence}-${Date.now()}.png`
  const dir = loginQrDir()
  mkdirSync(dir, { recursive: true })
  const target = join(dir, fileName)
  writeFileSync(target, bytes, { mode: 0o600 })
  for (const name of readdirSync(dir)) {
    if (name.startsWith(LOGIN_QR_PREFIX) && name.endsWith('.png') && name !== fileName) {
      try { rmSync(join(dir, name), { force: true }) } catch { /* previous asset may still be rendering */ }
    }
  }
  lastPublishedQrName = fileName
  return `assets/${fileName}`
}

async function finishLoginSuccess(runId: number, preservedSession = false): Promise<DoubaoLoginState> {
  if (runId !== loginRunId) return loginState
  const startedAt = loginState.startedAt
  const verifyBudgetMs = envMs('DOUBAO_ACP_LOGIN_VERIFY_TIMEOUT_MS', 45000, 1000)
  const verifyStarted = Date.now()
  let { auth } = await currentActiveAuth(true)
  while (runId === loginRunId && auth.state !== 'ok') {
    if (Date.now() - verifyStarted >= verifyBudgetMs) break
    // A confirmed logged-out state persists; give only a short grace window for
    // the shared service to register the new session. `unknown` means the shared
    // service is still restarting and deserves the full verification window.
    const graceMs = auth.state === 'failed' ? Math.min(verifyBudgetMs, 8000) : verifyBudgetMs
    if (Date.now() - verifyStarted >= graceMs) break
    await sleepMs(1200)
    if (runId !== loginRunId) return loginState
    auth = await readAuth(false)
  }
  if (runId !== loginRunId) return loginState
  if (auth.state !== 'ok') {
    switchInProgress = false
    switchSourceUserId = null
    clearLoginQr()
    return publishLogin({
      state: 'failed',
      message: `官方登录进程已结束，但未确认到已验证的登录状态（已等待 ${Math.round((Date.now() - verifyStarted) / 1000)}s）：${auth.detail}。请点击“登录 CLI”重试，若仍失败可在终端运行 doubao auth status --verify 查看。`,
      qrAsset: null,
      startedAt
    })
  }
  const generation = ++modelRefreshGeneration
  const models = auth.userId ? await refreshAccountModels(auth.userId, generation) : null
  if (runId !== loginRunId) return loginState
  clearLoginQr()
  statusCache = null
  usageCache = null
  switchInProgress = false
  const switched = Boolean(switchSourceUserId && auth.userId && switchSourceUserId !== auth.userId)
  switchSourceUserId = null
  const next = publishLogin({
    state: 'signed-in',
    message: preservedSession
      ? `CLI 当前已是登录状态${auth.userId ? `（用户 ${auth.userId}）` : ''}，官方登录保留了现有会话、未重复扫码。${models ? '模型列表已刷新。' : ''}如需换号请点击“引导换号”。`
      : `登录成功${auth.userId ? `（用户 ${auth.userId}）` : ''}；${models ? `当前账号模型列表已刷新，会话将优先使用 ${models.selectedModelName}` : '模型列表暂未刷新，新会话将使用 CLI 当前默认模型'}。${switched ? '旧账号会话已隔离，' : ''}请新建聊天使用本次登录；若换号后额度提示授权属于旧账号，请在下方“更新额度授权 Cookie”中绑定新账号的网页 Cookie。`,
    qrAsset: null,
    startedAt: loginState.startedAt
  })
  try { api?.panels.post('doubao.changed', await buildStatus(false)) } catch { /* panel may be closed */ }
  if (api) await pushUsageStatus(true)
  return next
}

async function killLoginChild(child: ChildProcessByStdio<null, Readable, Readable> | null): Promise<void> {
  if (!child || child.exitCode !== null) return
  await new Promise<void>((resolveWait) => {
    let settled = false
    const done = (): void => {
      if (settled) return
      settled = true
      clearTimeout(timer)
      resolveWait()
    }
    const timer = setTimeout(done, 1500)
    child.once('close', done)
    try { child.kill() } catch { done() }
  })
}

async function stopLogin(state: 'cancelled' | 'expired', message: string): Promise<DoubaoLoginState> {
  loginRunId++
  switchInProgress = false
  modelRefreshGeneration++
  clearLoginTimers()
  const child = loginProcess
  loginProcess = null
  if (state === 'cancelled') switchSourceUserId = null
  const next = publishLogin({ state, message, qrAsset: null, startedAt: loginState.startedAt })
  await killLoginChild(child)
  clearLoginQr()
  return next
}

type LoginAttemptResult = {
  qrShown: boolean
  code: number | null
  output: string
  cancelled: boolean
  handled: boolean
  expired?: boolean
  spawnError?: string
}

/**
 * Run one `doubao login --qr=png` child to completion.
 * - Does NOT kill the child when the PNG path is printed before the file is ready.
 * - On success/close publishes signed-in / expired / failed unless cancelled.
 * - Resolves with metadata so the caller retries only pre-QR transient failures.
 */
function runOneLoginAttempt(runId: number, startedAt: number, attempt: number): Promise<LoginAttemptResult> {
  return new Promise((resolveAttempt) => {
    if (runId !== loginRunId) {
      resolveAttempt({ qrShown: false, code: null, output: '', cancelled: true, handled: false })
      return
    }
    let output = ''
    let qrShown = false
    let settled = false
    let publishing = false
    let lastQrError = ''
    let postQrTimer: ReturnType<typeof setTimeout> | null = null
    let attemptTimer: ReturnType<typeof setTimeout> | null = null

    const finish = (result: LoginAttemptResult): void => {
      if (settled) return
      settled = true
      if (attemptTimer) clearTimeout(attemptTimer)
      if (postQrTimer) clearTimeout(postQrTimer)
      loginTimers.delete(attemptTimer!)
      if (postQrTimer) loginTimers.delete(postQrTimer)
      resolveAttempt(result)
    }

    let child: ChildProcessByStdio<null, Readable, Readable>
    try {
      child = spawn(DOUBAO_EXE, ['login', '--qr=png'], { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] })
    } catch (error) {
      resolveAttempt({ qrShown: false, code: null, output: String(error), cancelled: false, handled: false, spawnError: error instanceof Error ? error.message : String(error) })
      return
    }
    loginProcess = child

    const publishQrOnceReady = async (): Promise<void> => {
      if (publishing || qrShown || settled) return
      publishing = true
      for (let i = 0; i < 40; i++) {
        if (runId !== loginRunId || settled || child.exitCode !== null) {
          publishing = false
          return
        }
        const source = qrPathFromOutput(output)
        if (!source) {
          await sleepMs(100)
          continue
        }
        try {
          const qrAsset = publishQr(source)
          if (runId !== loginRunId || settled) return
          qrShown = true
          switchInProgress = false
          publishLogin({
            state: 'qr',
            message: '请用豆包 App 扫码并在手机上确认登录（二维码约 60 秒有效，过期会自动换新码，无需手动刷新）。',
            qrAsset,
            startedAt
          })
          // Once QR is on screen, bound this QR's scan window and auto-refresh
          // through runLoginFlow instead of leaving a dead 'expired' state.
          postQrTimer = loginTimeout(envMs('DOUBAO_ACP_LOGIN_SCAN_MS', 75000, 1000), () => {
            if (runId !== loginRunId || settled || loginState.state !== 'qr') return
            output += '\n扫码等待超时，自动换取新二维码'
            try { child.kill() } catch { /* close handler resolves */ }
          })
          publishing = false
          return
        } catch (error) {
          lastQrError = error instanceof Error ? error.message : String(error)
          await sleepMs(150)
        }
      }
      publishing = false
      // CLI printed a path but never produced a readable PNG: stop this attempt.
      if (!qrShown && runId === loginRunId && !settled) {
        output += `\n二维码文件读取失败: ${lastQrError}`
        try { child.kill() } catch { /* close handler resolves */ }
      }
    }

    // Decode stdout/stderr as continuous UTF-8 streams: a Chinese phrase split
    // across two data events must not become U+FFFD and evade keyword matching.
    const stdoutDecoder = new StringDecoder('utf8')
    const stderrDecoder = new StringDecoder('utf8')
    const appendDecoded = (text: string): void => {
      if (!text) return
      output = `${output}${text}`.slice(-16 * 1024)
      if (qrShown || publishing || settled) return
      const source = qrPathFromOutput(output)
      if (source) void publishQrOnceReady()
    }

    child.stdout.on('data', (chunk: Buffer | string) =>
      appendDecoded(stdoutDecoder.write(typeof chunk === 'string' ? Buffer.from(chunk, 'utf8') : chunk)))
    child.stderr.on('data', (chunk: Buffer | string) =>
      appendDecoded(stderrDecoder.write(typeof chunk === 'string' ? Buffer.from(chunk, 'utf8') : chunk)))

    let spawnErrorMessage: string | undefined
    child.on('error', (error) => {
      spawnErrorMessage = error.message
      output += `\n${error.message}`
    })

    attemptTimer = loginTimeout(envMs('DOUBAO_ACP_LOGIN_QR_TIMEOUT_MS', 40000, 500), () => {
      if (settled || qrShown) return
      output += '\n等待二维码输出超时'
      try { child.kill() } catch { /* already exited */ }
    })

    child.on('close', (code) => {
      if (loginProcess === child) loginProcess = null
      if (settled) return
      void (async () => {
        if (runId !== loginRunId || loginState.state === 'cancelled') {
          finish({ qrShown, code, output, cancelled: true, handled: false })
          return
        }
        const clean = stripAnsi(output)
        if (!qrShown) {
          const preserved = code === 0 && /Session preserved|保留当前会话/i.test(clean)
          if (preserved) {
            const next = await finishLoginSuccess(runId, true)
            finish({ qrShown: true, code, output: `${output}\n${next.message}`, cancelled: false, handled: next.state === 'signed-in' })
            return
          }
          finish({ qrShown: false, code, output: lastQrError ? `${output}\n${lastQrError}` : output, cancelled: false, handled: false, spawnError: spawnErrorMessage })
          return
        }
        if (code === 0) {
          const next = await finishLoginSuccess(runId, false)
          finish({ qrShown: true, code, output: `${output}\n${next.message}`, cancelled: runId !== loginRunId, handled: next.state === 'signed-in' })
          return
        }
        clearLoginQr()
        const rejected = /拒绝.*登录|拒绝本次登录/.test(clean)
        if (rejected) {
          switchInProgress = false
          publishLogin({
            state: 'failed',
            message: '你已在手机上拒绝本次登录。如需换号，请点击“登录 CLI”重新生成二维码。',
            qrAsset: null,
            startedAt
          })
          finish({ qrShown: true, code, output, cancelled: false, handled: true })
          return
        }
        // Recoverable only: QR expired OR login/shared service restarted while
        // scanning. Hard errors (e.g. generic Login failed) surface immediately.
        const recoverable = /二维码.*(过期|失效)|过期.*二维码|expired|等待扫码确认超时|扫码确认超时|超时|timed?\s*out/i.test(clean) ||
          loginTransientOutput(clean, code)
        if (!recoverable) {
          switchInProgress = false
          const tailLines = clean.split(/\r?\n/).map((line) => line.trim()).filter((line) => line && !line.startsWith('[cli-chat]')).slice(-2).join('；').slice(0, 220)
          publishLogin({
            state: 'failed',
            message: `官方 CLI 登录未完成（exit ${code ?? '?'}${tailLines ? `：${tailLines}` : ''}）。请点击“登录 CLI”或“刷新二维码”重试。`,
            qrAsset: null,
            startedAt
          })
          finish({ qrShown: true, code, output, cancelled: false, handled: true })
          return
        }
        finish({
          qrShown: false,
          code,
          output: `${output}\n${clean}`,
          cancelled: false,
          handled: false,
          expired: true
        })
      })()
    })
  })
}

function loginTransientOutput(text: string, code: number | null, spawnError?: string): boolean {
  if (spawnError && /ENOENT|EAGAIN|EBUSY|spawn/i.test(spawnError)) return true
  if (code === 7) return true
  // Never auto-retry explicit user rejection or extra-verification requirements.
  if (/拒绝.*登录|拒绝本次登录|该账号需要额外验证|无法创建二维码临时目录/.test(text)) return false
  return /conflict|正在切换账号|稍后重试|共享服务|ShellAPI|服务正在停止|无法确认登录状态|复核|等待服务响应超时|连接共享服务超时|服务路径无效|已有登录正在进行|无法启动共享服务|正被其他|进程使用|等待该进程退出|登录会话服务|登录会话初始化失败|无法建立登录会话|无法初始化登录流程|无法连接登录服务|登录服务暂时不可用|身份验证服务|设备注册服务|登录服务返回了无法识别的结果|无法生成或保存二维码|二维码已过期|二维码.*过期|等待二维码输出超时|二维码文件读取失败|扫码等待超时|超时|timed?\s*out|discovery|mojo\.connect/i.test(text)
}

async function runLoginFlow(runId: number, afterSwitch: boolean): Promise<void> {
  const startedAt = loginState.startedAt ?? Date.now()
  const budgetMs = envMs('DOUBAO_ACP_LOGIN_BUDGET_MS', 300000, 500)
  const retryBaseMs = envMs('DOUBAO_ACP_LOGIN_RETRY_MS', 3000, 20)
  const maxAutoQrRefreshes = Math.max(0, Number(process.env.DOUBAO_ACP_MAX_QR_REFRESHES ?? 3) || 3)
  let autoQrRefreshes = 0
  let lastExpired = false
  try {
    for (let attempt = 1; ; attempt++) {
      if (runId !== loginRunId) return
      const outcome = await runOneLoginAttempt(runId, startedAt, attempt)
      if (outcome.cancelled || runId !== loginRunId) return
      if (outcome.handled) {
        switchInProgress = false
        return
      }
      lastExpired = Boolean(outcome.expired)
      const clean = stripAnsi(outcome.output).replace(/\s+/g, ' ').trim()
      const canAutoRefresh = outcome.expired ? autoQrRefreshes < maxAutoQrRefreshes : true
      if (canAutoRefresh && (outcome.expired || loginTransientOutput(outcome.output, outcome.code, outcome.spawnError))) {
        if (outcome.expired) autoQrRefreshes++
        const delay = outcome.expired ? Math.min(1200, retryBaseMs) : Math.min(retryBaseMs * Math.min(attempt, 4), 15000)
        if (Date.now() - startedAt + delay < budgetMs) {
          const elapsed = Math.max(1, Math.round((Date.now() - startedAt) / 1000))
          publishLogin({
            state: 'starting',
            message: outcome.expired
              ? `二维码已过期或登录会话中断，正在自动获取新二维码（自动换码 ${autoQrRefreshes}/${maxAutoQrRefreshes} 次）…`
              : afterSwitch || attempt > 1
                ? `豆包后台登录服务仍在恢复，正在自动重试获取二维码（第 ${attempt + 1} 次尝试，已等待 ${elapsed}s）…`
                : `正在等待豆包后台服务准备就绪（已等待 ${elapsed}s）…`,
            qrAsset: null,
            startedAt
          })
          await sleepMs(delay)
          continue
        }
      }
      switchInProgress = false
      clearLoginQr()
      const shortDetail = clean.slice(-200) || outcome.spawnError || `退出码 ${outcome.code ?? '?'}`
      publishLogin({
        state: lastExpired ? 'expired' : 'failed',
        message: lastExpired
          ? `二维码多次过期未完成扫码（已自动换码 ${autoQrRefreshes} 次）。请准备好豆包 App 后点击“刷新二维码”获取新二维码。`
          : `未能获取登录二维码（尝试 ${attempt} 次）：${shortDetail}。请点击“刷新二维码”重试，或在终端运行 doubao login 查看详情。`,
        qrAsset: null,
        startedAt
      })
      return
    }
  } catch (error) {
    if (runId !== loginRunId) return
    switchInProgress = false
    clearLoginQr()
    publishLogin({
      state: 'failed',
      message: `登录流程异常中断：${error instanceof Error ? error.message : String(error)}。请点击“刷新二维码”重试。`,
      qrAsset: null,
      startedAt
    })
  }
}

function startLoginInternal(forceRestart: boolean): DoubaoLoginState {
  if (!existsSync(DOUBAO_EXE)) {
    return publishLogin({ state: 'failed', message: `未找到官方豆包 CLI：${DOUBAO_EXE}`, qrAsset: null, startedAt: null })
  }
  if (!forceRestart) {
    if (switchInProgress) return loginState
    if (loginProcess && loginProcess.exitCode === null && (loginState.state === 'starting' || loginState.state === 'qr')) return loginState
  }
  // Invalidate any previous background loop without publishing an intermediate
  // 'cancelled' state over the new 'starting' state.
  loginRunId++
  const runId = loginRunId
  switchInProgress = false
  clearLoginTimers()
  const previousChild = loginProcess
  loginProcess = null
  if (previousChild) void killLoginChild(previousChild)
  modelRefreshGeneration++
  clearLoginQr()
  const startedAt = Date.now()
  publishLogin({ state: 'starting', message: '正在启动官方豆包 CLI 登录并获取二维码…', qrAsset: null, startedAt })
  void runLoginFlow(runId, false)
  return loginState
}

async function startLogin(): Promise<DoubaoLoginState> {
  return startLoginInternal(false)
}

async function switchAccount(): Promise<DoubaoLoginState> {
  if (switchInProgress) return loginState
  if (loginProcess && loginProcess.exitCode === null && loginState.state === 'qr') {
    return publishLogin({
      ...loginState,
      message: '当前换号二维码仍在有效期内，请直接用豆包 App 扫码；若二维码已扫不上，请点击“刷新二维码”而不是重复换号。'
    })
  }
  if (!existsSync(DOUBAO_EXE)) {
    return publishLogin({ state: 'failed', message: `未找到官方豆包 CLI：${DOUBAO_EXE}`, qrAsset: null, startedAt: null })
  }
  loginRunId++
  const runId = loginRunId
  clearLoginTimers()
  const previousChild = loginProcess
  loginProcess = null
  if (previousChild) void killLoginChild(previousChild)

  switchInProgress = true
  switchSourceUserId = lastAuthUserId
  modelRefreshGeneration++
  clearLoginQr()
  const startedAt = Date.now()
  publishLogin({
    state: 'starting',
    message: '正在切换账号：正在退出旧账号并准备登录二维码，二维码生成后会自动显示…',
    qrAsset: null,
    startedAt
  })

  void (async () => {
    try {
      await withdrawUsageDisplay({ state: 'unknown', detail: '', userId: null }, '正在切换豆包账号，旧账号额度已撤下。')
      if (runId !== loginRunId) return
      const dir = await shimDir()
      pendingModelPreference = readLastModelPreference(dir) ?? modelPreference(readAccountModelState(dir))
      clearAccountModelState(dir)

      // Skip a redundant logout when the CLI is already logged out: repeated
      // `logout` calls tear down the shared service again and race QR creation.
      const preAuth = await readAuth(false)
      if (runId !== loginRunId) return
      let result = { ok: true, text: 'already logged out', stdout: '' }
      if (preAuth.state !== 'failed') {
        publishLogin({
          state: 'starting',
          message: '正在退出旧账号并释放登录服务占用…',
          qrAsset: null,
          startedAt
        })
        result = await run(DOUBAO_EXE, ['logout'], envMs('DOUBAO_ACP_LOGOUT_TIMEOUT_MS', 45000, 100))
      }
      if (runId !== loginRunId) return
      // Fence after logout so Orca is not spawning fresh ACP children into the
      // service while logout is tearing down its JS runtime.
      await fenceAccountSessions()
      if (runId !== loginRunId) return
      statusCache = null

      if (!result.ok) {
        const after = await readAuth(false)
        if (runId !== loginRunId) return
        if (after.state === 'ok') {
          switchInProgress = false
          switchSourceUserId = null
          publishLogin({
            state: 'failed',
            message: `官方退出登录未完成（${stripAnsi(result.text).slice(-160) || '服务忙或超时'}），当前账号仍处于登录状态。请点击“刷新二维码”或重试“引导换号”，也可在终端运行 doubao logout。`,
            qrAsset: null,
            startedAt
          })
          return
        }
      }
      clearAccountModelState(dir)
      publishLogin({
        state: 'starting',
        message: '已退出旧账号，正在请求官方登录二维码（后台服务重启期间会自动重试）…',
        qrAsset: null,
        startedAt
      })
      await runLoginFlow(runId, true)
    } catch (error) {
      if (runId !== loginRunId) return
      switchInProgress = false
      publishLogin({
        state: 'failed',
        message: `换号流程中断：${error instanceof Error ? error.message : String(error)}。请点击“登录 CLI”重新登录。`,
        qrAsset: null,
        startedAt
      })
    }
  })()
  return loginState
}

async function checkActiveIdentity(): Promise<void> {
  if (identityMonitorBusy || loginActive()) return
  identityMonitorBusy = true
  try {
    const probe = await currentActiveAuth(false)
    if (probe.observation.transitioned) await refreshModelsForObservation(probe.observation)
    if (probe.observation.transitioned && probe.observation.verifiedUserId) {
      await pushUsageStatus(true)
    }
  } finally {
    identityMonitorBusy = false
  }
}

/** Narrow integration hooks for the repository's fake-CLI tests. */
export const testHooks = {
  loginState: (): DoubaoLoginState => loginState,
  startLogin,
  stopLogin,
  switchAccount,
  clearLoginQr,
  qrPathFromOutput,
  publishQr,
  readAuth,
  buildUsage,
  setUsageCookie,
  cookieAccountId,
  pushUsageStatus,
  checkActiveIdentity,
  runtimeHealth,
  fenceAccountSessions,
  parseAccountModels,
  refreshAccountModelsForTest: (userId: string) => {
    const generation = ++modelRefreshGeneration
    return refreshAccountModels(userId, generation)
  },
  readAccountModelState: async () => readAccountModelState(await shimDir()),
  readBridgeForTest: (shimPath: string, dbPath: string) => readBridge(shimPath, dbPath),
  invalidateModelRefresh: () => { modelRefreshGeneration++ }
}

export default function activate(orca: OrcaWorkerApi): void {
  api = orca
  orca.panels.handle('doubao.status', async (input) => buildStatus(input?.force === true))
  orca.panels.handle('doubao.usage', async (input) => pushUsageStatus(input?.force === true))
  orca.panels.handle('doubao.usage.cookie.set', async (input) => setUsageCookie(input?.cookie ?? ''))
  orca.panels.handle('doubao.login.state', async () => loginState)
  orca.panels.handle('doubao.login.start', async () => startLogin())
  orca.panels.handle('doubao.login.cancel', async () => stopLogin('cancelled', '已取消本次登录；未对现有已登录账号执行额外退出。'))
  orca.panels.handle('doubao.login.refresh', async () => startLoginInternal(true))
  orca.panels.handle('doubao.account.switch', async ({ confirmed }) => {
    if (confirmed !== true) throw new Error('换号必须由面板明确确认')
    return switchAccount()
  })

  orca.commands.register('doubao.check', async () => {
    const s = await buildStatus(true)
    return [
      `豆包 CLI：${s.cli.exists ? '已安装' : '缺失'}（${s.cli.path}）`,
      `插件：${s.env.pluginVersion}；官方运行时硬链接：${s.runtime.state === 'ok' ? '未发现' : s.runtime.linked.map((item) => `${item.path} nlink=${item.links}`).join('，')}`,
      `登录：${s.auth.state} - ${s.auth.detail}`,
      `Shim：${s.shim.exists ? `已安装，${Math.round(s.shim.bytes / 1024)} KB` : '缺失'}（${s.shim.path}）`,
      `桥接：${s.bridge.active ? '已接管 Kimi 槽位' : '未接管'} - ${s.bridge.note}`
    ].join('\n')
  })

  orca.commands.register('doubao.usage', async () => {
    const u = await pushUsageStatus(true)
    if (!u.ok) return `豆包额度不可用：${u.error ?? '未知错误'}`
    const reset = u.quota.resetAt ? new Date(u.quota.resetAt).toLocaleString('zh-CN') : '未知'
    return [
      `套餐：${u.quota.plan || '未知'}`,
      `剩余：${u.quota.remaining.toLocaleString()}（套餐 ${u.quota.packageRemaining.toLocaleString()} + 赠送 ${u.quota.giftRemaining.toLocaleString()}）`,
      `套餐已用：${u.quota.packageUsed.toLocaleString()}/${u.quota.packageTotal.toLocaleString()}（${Math.round(u.quota.packageUsedPercent)}%），刷新时间 ${reset}`,
      `近 30 天：${u.spend.points.toFixed(2)} 点 / ${u.spend.entries} 条；今日 ${u.spend.today.toFixed(2)} 点`,
      `按模型：${u.spend.byModel.map((m) => `${m.name} ${m.points.toFixed(2)}`).join('，') || '无'}`,
      '原始 token 数：豆包 ACP 未透出；点数即按 token 折算的额度指标'
    ].join('\n')
  })

  orca.commands.register('doubao.install', async () => {
    const result = await patchOverride(join(await shimDir(), SHIM_NAME))
    orca.log(result.steps.join(' | '))
    return result.steps.join('\n')
  })

  void buildStatus(true)
    .then((s) =>
      orca.host.call('statusBar.update', {
        id: 'doubao-status',
        text: s.bridge.active && s.auth.state === 'ok' ? '豆包 OK' : '豆包',
        tone: s.bridge.active && s.auth.state === 'ok' ? 'success' : 'warning',
        tooltip: s.bridge.active ? '豆包 ACP 桥接已接管 Kimi 槽位' : '豆包 ACP 桥接尚未接管'
      })
    )
    .catch(() => undefined)

  void pushUsageStatus(true).catch(() => undefined)
  // The status-bar slot may not be registered yet when the worker activates
  // during a plugin reload. Retry once the host has painted its chrome.
  for (const delay of [1500, 8000, 30000]) {
    const timer = setTimeout(() => void pushUsageStatus(false).catch(() => undefined), delay)
    timer.unref?.()
    disposers.push(() => clearTimeout(timer))
  }
  const usageTimer = setInterval(() => void pushUsageStatus(false).catch(() => undefined), 10 * 60 * 1000)
  usageTimer.unref?.()
  // External `doubao login/logout` has no plugin event. A lightweight identity
  // probe closes that gap: on any unknown or changed identity the old quota is
  // withdrawn, and only a newly verified user may trigger a forced refresh.
  const identityTimer = setInterval(() => void checkActiveIdentity().catch(() => undefined), 5000)
  identityTimer.unref?.()
  disposers.push(() => clearInterval(identityTimer))

  orca.panels.handle('doubao.install', async () => {
    const result = await patchOverride(join(await shimDir(), SHIM_NAME))
    orca.panels.post('doubao.changed', await buildStatus(true))
    orca.log(result.steps.join(' | '))
    return result
  })

  orca.panels.handle('doubao.restore', async () => {
    const result = await patchOverride(null)
    orca.panels.post('doubao.changed', await buildStatus(true))
    orca.log(result.steps.join(' | '))
    return result
  })

  orca.panels.handle('doubao.effort.set', async ({ effort }) => {
    const path = join(await shimDir(), EFFORT_NAME)
    return writeEffort(path, effort)
  })

  orca.panels.handle('doubao.logs', async ({ lines }) => ({
    text: tail(join(await shimDir(), 'logs', 'shim.log'), Math.max(1, Math.min(lines ?? 30, 200))).join('\n')
  }))
}

/** True when Orca's kimi slot still launches our shim, i.e. this plugin is in
 *  active use. Read-only; a missing/unreadable DB counts as "not wired". */
async function bridgeStillWired(): Promise<boolean> {
  try {
    if (!existsSync(DB)) return false
    const { DatabaseSync } = await import('node:sqlite')
    const db = new DatabaseSync(DB, { readOnly: true })
    try {
      const row = db.prepare("select payload from profile_state_documents where domain='settings'").get() as
        | { payload: string }
        | undefined
      if (!row) return false
      const settings = JSON.parse(row.payload) as { agentCmdOverrides?: Record<string, string> }
      const override = settings.agentCmdOverrides?.kimi
      if (!override) return false
      return basename(stripQuotes(override)).toLowerCase() === SHIM_NAME.toLowerCase()
    } finally {
      db.close()
    }
  } catch {
    return false
  }
}

/** Orca calls this when the worker stops — including an ordinary dev reload.
 *  Release timers here, but delete files ONLY when the bridge is no longer
 *  wired: unloading/rolling back is explicit, while a reload must never
 *  delete the shim (or its logs) that the live Kimi slot is still launching. */
export async function deactivate(): Promise<void> {
  modelRefreshGeneration++
  for (const dispose of disposers.splice(0)) {
    try {
      dispose()
    } catch {
      // best effort
    }
  }
  try {
    if (!(await bridgeStillWired())) cleanupPluginArtifacts({ shimDir: await shimDir() })
  } catch {
    // best effort
  }
  loginRunId++
  switchInProgress = false
  clearLoginTimers()
  if (loginTimer) { clearTimeout(loginTimer); loginTimer = null }
  if (loginProcess && loginProcess.exitCode === null) {
    try { loginProcess.kill() } catch { /* only our own login child */ }
  }
  loginProcess = null
  clearLoginQr()
  api = null
  usageGeneration++
  usagePresentationTicket++
  observedAuthUserId = undefined
  lastAuthUserId = null
  accountChangeObserved = false
  statusCache = null
  usageCache = null
}
