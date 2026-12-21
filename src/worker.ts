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
const USAGE_BASE = 'https://www.doubao.com'
/** Plugin-owned isolated CLI profiles for fast account switching. The active
 *  profile's directory is passed to the CLI as LOCALAPPDATA (Windows), while the
 *  system profile continues to use the account's normal CLI location. */
const ACCOUNTS_ROOT = IS_WIN ? join(LOCALAPPDATA, 'doubao-acp', 'accounts') : join(HOME, '.doubao-acp', 'accounts')
const PROFILES_PATH = join(ACCOUNTS_ROOT, 'profiles.json')
const ACTIVE_ACCOUNT_MARKER = 'doubao-acp-active-account.txt'
const MULTI_ACCOUNT_SUPPORTED = IS_WIN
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
let switchSourceUserId: string | null = null
let loginProcess: ChildProcessByStdio<null, Readable, Readable> | null = null
let loginTimer: ReturnType<typeof setTimeout> | null = null
let loginSequence = 0
let loginState: DoubaoLoginState = { state: 'idle', message: '尚未开始登录', qrAsset: null, startedAt: null }

type AccountProfile = {
  id: string
  userId: string
  kind: 'system' | 'isolated'
  createdAt: number
  lastUsedAt: number
}
type AccountsStore = { schema: 1; activeId: string; profiles: AccountProfile[] }
type LoginContext = { addAccount: boolean; stagingRoot: string | null }
let loginContext: LoginContext | null = null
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

function newSystemProfile(): AccountProfile {
  return { id: 'system', userId: '', kind: 'system', createdAt: 0, lastUsedAt: 0 }
}

function readAccountsStore(): AccountsStore {
  const fallback = (): AccountsStore => ({ schema: 1, activeId: 'system', profiles: [newSystemProfile()] })
  let parsed: any
  try {
    parsed = JSON.parse(readFileSync(PROFILES_PATH, 'utf8'))
  } catch {
    return fallback()
  }
  if (!parsed || parsed.schema !== 1 || !Array.isArray(parsed.profiles)) return fallback()
  const profiles: AccountProfile[] = []
  for (const item of parsed.profiles) {
    if (!item || typeof item.id !== 'string' || !item.id || typeof item.userId !== 'string') continue
    if (item.kind !== 'system' && item.kind !== 'isolated') continue
    if (!/^[a-zA-Z0-9_-]+$/.test(item.id)) continue
    profiles.push({
      id: item.id,
      userId: item.userId,
      kind: item.kind,
      createdAt: Number(item.createdAt) || 0,
      lastUsedAt: Number(item.lastUsedAt) || 0
    })
  }
  if (!profiles.some((p) => p.id === 'system')) profiles.unshift(newSystemProfile())
  const ids = new Set(profiles.map((p) => p.id))
  const activeId = typeof parsed.activeId === 'string' && ids.has(parsed.activeId) ? parsed.activeId : 'system'
  return { schema: 1, activeId, profiles }
}

function writeAccountsStore(store: AccountsStore): void {
  mkdirSync(ACCOUNTS_ROOT, { recursive: true })
  const tmp = `${PROFILES_PATH}.tmp-${process.pid}-${Date.now()}`
  writeFileSync(tmp, JSON.stringify(store, null, 2), 'utf8')
  renameSync(tmp, PROFILES_PATH)
}

function accountProfileRoot(profile: AccountProfile | null | undefined): string | null {
  return profile && profile.kind === 'isolated' ? join(ACCOUNTS_ROOT, 'profiles', profile.id) : null
}

function activeAccountProfile(): AccountProfile {
  const store = readAccountsStore()
  return store.profiles.find((p) => p.id === store.activeId) ?? store.profiles.find((p) => p.id === 'system') ?? newSystemProfile()
}

function activeAccountRoot(): string | null {
  return accountProfileRoot(activeAccountProfile())
}

function cliEnvForRoot(root: string | null): NodeJS.ProcessEnv {
  // Windows keeps USERPROFILE intact; only the vendor CLI's LOCALAPPDATA root
  // changes. The plugin never reads or copies the session files written there.
  return IS_WIN && root ? { ...process.env, LOCALAPPDATA: root } : { ...process.env }
}

function activeCliEnv(): NodeJS.ProcessEnv {
  return cliEnvForRoot(activeAccountRoot())
}

function ensureProfiles(auth: DoubaoStatus['auth']): AccountsStore {
  const store = readAccountsStore()
  let changed = false
  let system = store.profiles.find((p) => p.id === 'system')
  if (!system) {
    system = newSystemProfile()
    store.profiles.unshift(system)
    changed = true
  }
  if (store.activeId === 'system' && auth.state === 'ok' && auth.userId && system.userId !== auth.userId) {
    system.userId = auth.userId
    changed = true
  }
  if (!store.profiles.some((p) => p.id === store.activeId)) {
    store.activeId = 'system'
    changed = true
  }
  if (changed) {
    try { writeAccountsStore(store) } catch { /* status remains readable even if metadata cannot be refreshed */ }
  }
  return store
}

function nextProfileId(store: AccountsStore): string {
  const used = new Set(store.profiles.map((p) => p.id))
  for (let n = 1; n < 10000; n++) {
    const id = `acct-${n}`
    if (!used.has(id)) return id
  }
  return `acct-${Date.now()}`
}

let activeMarkerMemo: string | null | undefined = undefined

async function writeActiveAccountMarker(root: string | null): Promise<void> {
  const dir = await shimDir()
  mkdirSync(dir, { recursive: true })
  const path = join(dir, ACTIVE_ACCOUNT_MARKER)
  const tmp = `${path}.tmp-${process.pid}-${Date.now()}`
  writeFileSync(tmp, root ? `${root}\n` : '', 'utf8')
  renameSync(tmp, path)
  activeMarkerMemo = root
}

async function syncActiveAccountMarker(): Promise<void> {
  if (!MULTI_ACCOUNT_SUPPORTED) return
  const root = activeAccountRoot()
  if (activeMarkerMemo === root) return
  try { await writeActiveAccountMarker(root) } catch { /* shim may not be installed yet */ }
}

function invalidateAccountState(userId: string | null): void {
  statusCache = null
  usageCache = null
  usageGeneration++
  accountChangeObserved = true
  lastAuthUserId = userId
}

function run(file: string, args: string[], timeoutMs: number, env?: NodeJS.ProcessEnv): Promise<{ ok: boolean; text: string }> {
  return new Promise((resolve) => {
    execFile(file, args, { encoding: 'utf8', timeout: timeoutMs, windowsHide: true, ...(env ? { env } : {}) }, (err, stdout, stderr) => {
      const text = `${stdout ?? ''}${stderr ?? ''}`.trim()
      resolve({ ok: !err, text })
    })
  })
}

async function readAuth(verify = false, env?: NodeJS.ProcessEnv): Promise<DoubaoStatus['auth']> {
  if (!existsSync(DOUBAO_EXE)) return { state: 'failed', detail: `未找到 ${basename(DOUBAO_EXE)}`, userId: null }
  const result = await run(DOUBAO_EXE, verify ? ['auth', 'status', '--verify'] : ['auth', 'status'], 20000, env ?? activeCliEnv())
  const text = result.text.replace(/\s+/g, ' ').slice(0, 600)
  const transient = /conflict|无法在线复核|稍后重试|timeout/i.test(result.text)
  const denied = /未登录|尚未登录|not\s+logged\s+in|logged\s+out|expired/i.test(result.text)
  const ok = result.ok && !denied && /登录成功|已通过验证|logged\s+in/i.test(result.text)
  const userId = /(?:用户\s*ID|User\s*ID)\s*[：:]\s*([0-9]+)/i.exec(result.text)?.[1] ?? null
  return {
    state: transient ? 'unknown' : ok ? 'ok' : 'failed',
    detail: text || (result.ok ? '无输出' : '命令执行失败'),
    userId: ok ? userId : null
  }
}

function observeAuthUser(userId: string | null): boolean {
  const changed = Boolean(lastAuthUserId && userId && lastAuthUserId !== userId)
  if (changed) {
    usageCache = null
    usageGeneration++
    accountChangeObserved = true
  }
  if (userId) lastAuthUserId = userId
  return changed
}

async function readBridge(shimPath: string): Promise<DoubaoStatus['bridge']> {
  const base = { dbPath: DB, dbExists: existsSync(DB), override: null as string | null, active: false, note: '' }
  if (!base.dbExists) return { ...base, note: '未找到 Orca 的 profile-state.db' }
  try {
    const { DatabaseSync } = await import('node:sqlite')
    const db = new DatabaseSync(DB, { readOnly: true })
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
  const auth = await readAuth(false)
  observeAuthUser(auth.userId)
  const store = ensureProfiles(auth)
  await syncActiveAccountMarker()
  const accounts: DoubaoStatus['accounts'] = {
    supported: MULTI_ACCOUNT_SUPPORTED,
    activeId: store.activeId,
    profiles: store.profiles.map((profile) => ({
      id: profile.id,
      userId: profile.userId || null,
      kind: profile.kind,
      active: profile.id === store.activeId
    })),
    note: MULTI_ACCOUNT_SUPPORTED
      ? '每个账号使用独立的本机 CLI 配置目录；首次添加需扫码一次，之后切换无需扫码。插件不读取会话文件；切换会中断当前账号任务并要求新建聊天。'
      : 'macOS 暂未启用独立账号目录（避免改变 CLI 子进程的 HOME 环境影响工具和配置）；仍可使用“退出并重登”换号。'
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
    accounts,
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

function staleUsage(): DoubaoUsage {
  return emptyUsage(
    `额度查询期间 CLI 账号发生了变化，已丢弃旧请求结果；旧账号数据没有写入缓存。请在新账号登录稳定后点“重试”。${USAGE_OFFICIAL_PATH}。`,
    'unavailable'
  )
}

/** Read the quota pool and recent point-consuming entries. */
async function buildUsage(force = false): Promise<DoubaoUsage> {
  const auth = await readAuth(false)
  if (auth.state !== 'ok') {
    const state: DoubaoUsage['state'] = auth.state === 'failed' ? 'unauthorized' : 'failed'
    return emptyUsage(
      auth.state === 'failed'
        ? `豆包 CLI 尚未登录。请先使用面板里的“登录 CLI”；${USAGE_OFFICIAL_PATH}。`
        : `暂时无法确认豆包 CLI 登录状态：${auth.detail}`,
      state
    )
  }
  observeAuthUser(auth.userId)
  if (!force && usageCache && usageCache.userId === auth.userId && Date.now() - usageCache.at < 5 * 60 * 1000) return usageCache.usage
  if (!auth.userId) {
    return emptyUsage(
      `官方 CLI 表示已登录，但没有返回可用于同账号校验的用户 ID；为避免跨号显示，插件不会调用旧网页授权。请先点“刷新”重试 CLI 校验；仍无 ID 时请使用官方入口：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
  }
  let cookie = ''
  try {
    cookie = readFileSync(USAGE_COOKIE, 'utf8').trim()
  } catch {
    cookie = ''
  }
  if (!cookie) {
    const usage = emptyUsage(
      `插件没有可用的官方机器可读用量授权，不会提取或解密其他应用的登录凭据。请通过官方入口查看：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
    usageCache = { at: Date.now(), userId: auth.userId, usage }
    return usage
  }

  const cookieSha256 = createHash('sha256').update(cookie).digest('hex')
  const binding = readUsageBinding()
  if (binding && (binding.cliUserId !== auth.userId || binding.cookieSha256 !== cookieSha256)) {
    return emptyUsage(
      `插件自有的旧网页授权已绑定到另一个已验证 CLI 账号（用户 ${binding.cliUserId}），不会跨号复用。当前官方 CLI 没有提供机器可读额度授权；切回该账号后点“重试”可自动恢复，其他账号请使用官方入口：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
  }
  if (!binding && accountChangeObserved) {
    return emptyUsage(
      `检测到 CLI 账号已变化，但现有插件自有网页授权没有可验证的账号绑定，因此不会尝试旧授权。当前官方 CLI 没有机器可读额度接口；请点“重试”复核登录状态，或通过官方入口查看：${USAGE_OFFICIAL_PATH}。`,
      'unavailable'
    )
  }

  const requestGeneration = usageGeneration
  const requestUserId = auth.userId

  try {
    const overview = await postUsage('/alice/commerce/sale/subscription/overview/', {}, cookie)
    if (!binding) {
      const authorizedUserId = overviewUserId(overview)
      if (!authorizedUserId) {
        return emptyUsage(
          `额度接口没有返回可与 CLI 用户 ${requestUserId} 核对的账号 ID，因此本次响应已丢弃且不会绑定旧网页授权。当前官方 CLI 没有机器可读额度授权；请点“重试”复核，仍无 ID 时使用官方入口：${USAGE_OFFICIAL_PATH}。`,
          'unavailable'
        )
      }
      if (authorizedUserId !== requestUserId) {
        return emptyUsage(
          `额度授权属于用户 ${authorizedUserId}，与当前已验证 CLI 用户 ${requestUserId} 不一致；旧号响应已丢弃。请切回授权所属账号后点“重试”，或使用官方入口：${USAGE_OFFICIAL_PATH}。`,
          'unavailable'
        )
      }
      writeUsageBinding(requestUserId, cookieSha256)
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
    const finalAuth = await readAuth(false)
    observeAuthUser(finalAuth.userId)
    if (
      usageGeneration !== requestGeneration ||
      finalAuth.state !== 'ok' ||
      !requestUserId ||
      finalAuth.userId !== requestUserId
    ) return staleUsage()
    usageCache = { at: Date.now(), userId: auth.userId, usage }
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
    usageCache = { at: Date.now() - 4 * 60 * 1000, userId: auth.userId, usage }
    return usage
  }
}

async function pushUsageStatus(force = false): Promise<DoubaoUsage> {
  const usage = await buildUsage(force)
  if (!api) return usage
  const text = usage.ok ? `豆包 ${compact(usage.quota.remaining)}` : '豆包 —'
  const tone = usage.ok ? (usage.quota.packageUsedPercent >= 95 ? 'danger' : usage.quota.packageUsedPercent >= 80 ? 'warning' : 'success') : 'neutral'
  const tooltip = usage.ok
    ? `豆包额度：剩余 ${usage.quota.remaining.toLocaleString()}（${usage.quota.plan}）；套餐 ${usage.quota.packageUsed.toLocaleString()}/${usage.quota.packageTotal.toLocaleString()}（已用 ${Math.round(usage.quota.packageUsedPercent)}%）；赠送剩余 ${usage.quota.giftRemaining.toLocaleString()}；今日 ${usage.spend.today.toFixed(2)} 点`
    : `豆包额度不可用：${usage.error ?? '未知错误'}`
  await api.host.call('statusBar.update', { id: 'doubao-quota', text, tone, tooltip }).catch(() => undefined)
  try {
    api.panels.post('doubao.usageChanged', usage)
  } catch {
    // The panel may be closed; the status bar update is still useful.
  }
  return usage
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

function loginQrAssets(): string[] {
  const root = join(pluginDir(), 'assets')
  return [join(root, 'doubao-login-qr-a.png'), join(root, 'doubao-login-qr-b.png')]
}

function clearLoginQr(): void {
  for (const path of loginQrAssets()) {
    try { rmSync(path, { force: true }) } catch { /* best effort */ }
  }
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

function qrPathFromOutput(text: string): string | null {
  const matches = text.match(/(?:[A-Za-z]:[\\/]|\/)[^\r\n"'<>]*?\.png/gi) ?? []
  return matches.length ? matches[matches.length - 1].trim() : null
}

function publishQr(source: string): string {
  if (!isAbsolute(source) || !existsSync(source)) throw new Error('官方 CLI 返回的二维码路径不可用')
  const bytes = readFileSync(source)
  if (bytes.length < 8 || bytes.length > 2 * 1024 * 1024 || !bytes.subarray(0, 8).equals(Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]))) {
    throw new Error('官方 CLI 返回的文件不是有效的 PNG 二维码')
  }
  const assets = loginQrAssets()
  const index = loginSequence++ % assets.length
  mkdirSync(dirname(assets[index]), { recursive: true })
  rmSync(assets[index], { force: true })
  copyFileSync(source, assets[index])
  const stale = assets[1 - index]
  try { rmSync(stale, { force: true }) } catch { /* best effort */ }
  return `assets/${basename(assets[index])}`
}

function cleanupStagingRoot(context: LoginContext | null): void {
  if (!context?.stagingRoot) return
  try { rmSync(context.stagingRoot, { recursive: true, force: true }) } catch { /* best effort */ }
}

function installProfileRoot(stagingRoot: string, finalRoot: string): void {
  mkdirSync(dirname(finalRoot), { recursive: true })
  let backup: string | null = null
  if (existsSync(finalRoot)) {
    backup = `${finalRoot}.old-${process.pid}-${Date.now()}`
    renameSync(finalRoot, backup)
  }
  try {
    renameSync(stagingRoot, finalRoot)
  } catch (error) {
    if (backup) {
      try { if (!existsSync(finalRoot)) renameSync(backup, finalRoot) } catch { /* keep original error */ }
    }
    throw error
  }
  if (backup) {
    try { rmSync(backup, { recursive: true, force: true }) } catch { /* best effort */ }
  }
}

async function commitAddedProfile(userId: string, stagingRoot: string): Promise<{ ok: boolean; message: string; profileId?: string }> {
  try {
    const store = readAccountsStore()
    const previousActiveId = store.activeId
    const previousActive = store.profiles.find((p) => p.id === previousActiveId) ?? store.profiles.find((p) => p.id === 'system')
    let system = store.profiles.find((p) => p.id === 'system')
    if (!system) {
      system = newSystemProfile()
      store.profiles.unshift(system)
    }
    const systemAuth = await readAuth(false, cliEnvForRoot(null))
    if (systemAuth.state === 'ok' && systemAuth.userId) system.userId = systemAuth.userId

    const existingSystem = systemAuth.state === 'ok' && systemAuth.userId === userId
      ? store.profiles.find((p) => p.kind === 'system')
      : undefined
    const existingIsolated = store.profiles.find((p) => p.kind === 'isolated' && p.userId === userId)
    let target: AccountProfile
    let installMode: 'discard' | 'replace' | 'new'
    if (existingSystem) {
      target = existingSystem
      installMode = 'discard'
    } else if (existingIsolated) {
      target = existingIsolated
      installMode = 'replace'
    } else {
      const id = nextProfileId(store)
      target = { id, userId, kind: 'isolated', createdAt: Date.now(), lastUsedAt: Date.now() }
      installMode = 'new'
    }

    await fenceAccountSessions()
    if (installMode === 'discard') {
      rmSync(stagingRoot, { recursive: true, force: true })
    } else if (installMode === 'replace') {
      installProfileRoot(stagingRoot, accountProfileRoot(target)!)
      target.userId = userId
      target.lastUsedAt = Date.now()
    } else {
      const finalRoot = join(ACCOUNTS_ROOT, 'profiles', target.id)
      mkdirSync(dirname(finalRoot), { recursive: true })
      renameSync(stagingRoot, finalRoot)
      store.profiles.push(target)
    }

    store.activeId = target.id
    writeAccountsStore(store)
    await writeActiveAccountMarker(accountProfileRoot(target))
    const verified = await readAuth(false, cliEnvForRoot(accountProfileRoot(target)))
    if (verified.state !== 'ok' || verified.userId !== userId) {
      store.activeId = previousActiveId
      writeAccountsStore(store)
      await writeActiveAccountMarker(accountProfileRoot(previousActive))
      invalidateAccountState(previousActive?.userId || null)
      return { ok: false, message: `添加账号后校验失败：${verified.detail || '目标账号会话不可用'}。已恢复原账号，请重新添加该账号。` }
    }
    invalidateAccountState(userId)
    return { ok: true, profileId: target.id, message: `已添加并切换到用户 ${userId}` }
  } catch (error) {
    cleanupStagingRoot({ addAccount: true, stagingRoot })
    return { ok: false, message: `添加账号失败：${error instanceof Error ? error.message : String(error)}` }
  }
}

async function finishLoginSuccess(context: LoginContext, envRoot: string | null): Promise<DoubaoLoginState> {
  const env = cliEnvForRoot(envRoot)
  const auth = await readAuth(true, env)
  if (auth.state !== 'ok' || !auth.userId) {
    cleanupStagingRoot(context)
    loginContext = null
    clearLoginQr()
    return publishLogin({
      state: 'failed',
      message: `扫码流程已结束，但官方 CLI 未确认登录成功：${auth.detail}。请重试登录。`,
      qrAsset: null,
      startedAt: loginState.startedAt
    })
  }
  const models = await run(DOUBAO_EXE, ['model', 'list', '--json'], 60000, env)
  clearLoginQr()
  if (context.addAccount) {
    const commit = await commitAddedProfile(auth.userId, context.stagingRoot ?? '')
    loginContext = null
    switchSourceUserId = null
    if (!commit.ok) {
      return publishLogin({ state: 'failed', message: commit.message, qrAsset: null, startedAt: loginState.startedAt })
    }
    statusCache = null
    const next = publishLogin({
      state: 'signed-in',
      message: `${commit.message}（无需再次扫码）；${models.ok ? '当前账号模型列表已刷新' : '模型刷新失败，请稍后点“刷新”重试'}。旧账号会话已隔离，请新建聊天。`,
      qrAsset: null,
      startedAt: loginState.startedAt
    })
    try { api?.panels.post('doubao.changed', await buildStatus(true)) } catch { /* panel may be closed */ }
    try { api?.panels.post('doubao.usageChanged', await buildUsage(true)) } catch { /* panel may be closed */ }
    return next
  }

  const store = readAccountsStore()
  const active = store.profiles.find((p) => p.id === store.activeId) ?? store.profiles.find((p) => p.id === 'system')
  if (active) {
    active.userId = auth.userId
    active.lastUsedAt = Date.now()
    try { writeAccountsStore(store) } catch { /* metadata refresh is best effort */ }
  }
  loginContext = null
  statusCache = null
  usageCache = null
  observeAuthUser(auth.userId)
  const switched = Boolean(switchSourceUserId && auth.userId && switchSourceUserId !== auth.userId)
  switchSourceUserId = null
  const next = publishLogin({
    state: 'signed-in',
    message: `登录成功${auth.userId ? `（用户 ${auth.userId}）` : ''}；${models.ok ? '当前账号模型列表已刷新' : '模型刷新失败，请稍后点“刷新”重试'}。${switched ? '旧账号会话已隔离；' : ''}请新建聊天使用本次登录。`,
    qrAsset: null,
    startedAt: loginState.startedAt
  })
  try { api?.panels.post('doubao.changed', await buildStatus(true)) } catch { /* panel may be closed */ }
  try { api?.panels.post('doubao.usageChanged', await buildUsage(true)) } catch { /* panel may be closed */ }
  return next
}

async function stopLogin(state: 'cancelled' | 'expired', message: string): Promise<DoubaoLoginState> {
  const child = loginProcess
  const context = loginContext
  loginContext = null
  const next = publishLogin({ state, message, qrAsset: null, startedAt: loginState.startedAt })
  if (loginTimer) { clearTimeout(loginTimer); loginTimer = null }
  if (child && child.exitCode === null) {
    await new Promise<void>((resolve) => {
      const done = (): void => resolve()
      child.once('close', done)
      child.kill()
      setTimeout(done, 2000).unref?.()
    })
  }
  loginProcess = null
  cleanupStagingRoot(context)
  clearLoginQr()
  return next
}

async function beginLogin(addAccount: boolean): Promise<DoubaoLoginState> {
  if (loginProcess && loginProcess.exitCode === null) return loginState
  if (addAccount) {
    if (!MULTI_ACCOUNT_SUPPORTED) {
      return publishLogin({ state: 'failed', message: '当前平台暂未启用独立账号目录；请继续使用“退出并重登”换号。', qrAsset: null, startedAt: null })
    }
  } else {
    const auth = await readAuth(false)
    if (auth.state === 'ok') {
      return publishLogin({
        state: 'signed-in',
        message: `CLI 已登录${auth.userId ? `（用户 ${auth.userId}）` : ''}；不会自动退出。需要多账号时请点“添加账号”；更换当前账号请使用“退出并重登”并确认中断影响。`,
        qrAsset: null,
        startedAt: null
      })
    }
  }
  clearLoginQr()
  let stagingRoot: string | null = null
  if (addAccount) {
    mkdirSync(ACCOUNTS_ROOT, { recursive: true })
    stagingRoot = join(ACCOUNTS_ROOT, `staging-${process.pid}-${Date.now()}`)
    mkdirSync(stagingRoot, { recursive: true })
  }
  const context: LoginContext = { addAccount, stagingRoot }
  loginContext = context
  const envRoot = addAccount ? stagingRoot : activeAccountRoot()
  const startedAt = Date.now()
  publishLogin({
    state: 'starting',
    message: addAccount ? '正在启动官方豆包 CLI 扫码添加账号（不会退出当前账号）…' : '正在启动官方豆包 CLI 登录…',
    qrAsset: null,
    startedAt
  })
  let output = ''
  let cancelled = false
  const child = spawn(DOUBAO_EXE, ['login', '--qr=png'], {
    windowsHide: true,
    stdio: ['ignore', 'pipe', 'pipe'],
    env: cliEnvForRoot(envRoot)
  })
  loginProcess = child
  const accept = (chunk: Buffer | string): void => {
    output = `${output}${chunk.toString()}`.slice(-16 * 1024)
    if (loginState.state === 'qr') return
    const source = qrPathFromOutput(output)
    if (!source) return
    try {
      const qrAsset = publishQr(source)
      publishLogin({
        state: 'qr',
        message: addAccount
          ? '请使用豆包 App 扫描二维码添加账号；首次添加需扫码一次，不会退出或覆盖当前账号。'
          : '请使用豆包 App 扫描本次官方 CLI 会话二维码。二维码只保存在本机，登录结束即清除。',
        qrAsset,
        startedAt
      })
    } catch (error) {
      publishLogin({ state: 'failed', message: error instanceof Error ? error.message : String(error), qrAsset: null, startedAt })
      cancelled = true
      child.kill()
    }
  }
  child.stdout.on('data', accept)
  child.stderr.on('data', accept)
  child.on('error', (error) => {
    clearLoginQr()
    loginProcess = null
    if (loginContext === context) loginContext = null
    cleanupStagingRoot(context)
    publishLogin({ state: 'failed', message: `无法启动官方 CLI 登录：${error.message}`, qrAsset: null, startedAt })
  })
  child.on('close', (code) => {
    if (loginTimer) { clearTimeout(loginTimer); loginTimer = null }
    loginProcess = null
    if (cancelled || loginState.state === 'cancelled' || loginState.state === 'expired') return
    void (async () => {
      if (code === 0) await finishLoginSuccess(context, envRoot)
      else {
        clearLoginQr()
        if (loginContext === context) loginContext = null
        cleanupStagingRoot(context)
        const expired = /二维码.*(过期|失效)|expired|timed?\s*out/i.test(output)
        publishLogin({
          state: expired ? 'expired' : 'failed',
          message: expired ? '二维码已过期，请点“刷新二维码”重新发起官方登录。' : `官方 CLI 登录失败（exit ${code ?? '?'}）。当前账号未恢复时，请重新点“登录 CLI”。`,
          qrAsset: null,
          startedAt
        })
      }
    })()
  })
  loginTimer = setTimeout(() => {
    cancelled = true
    void stopLogin('expired', '二维码等待超过 2 分钟，已取消本次登录。请刷新二维码后重试。')
  }, 2 * 60 * 1000)
  loginTimer.unref?.()
  return loginState
}

async function startLogin(): Promise<DoubaoLoginState> {
  return beginLogin(false)
}

async function startAddAccountLogin(): Promise<DoubaoLoginState> {
  if (loginProcess) await stopLogin('cancelled', '已取消上一轮登录。')
  return beginLogin(true)
}

async function activateAccount(profileId: string, confirmed = false): Promise<DoubaoAction> {
  if (!MULTI_ACCOUNT_SUPPORTED) return { ok: false, steps: ['当前平台暂未启用多账号快速切换。'] }
  if (confirmed !== true) return { ok: false, steps: ['需要面板二次确认后才会切换账号。'] }
  if (loginProcess) await stopLogin('cancelled', '已取消上一轮登录。')
  const store = readAccountsStore()
  const target = store.profiles.find((p) => p.id === profileId)
  if (!target) return { ok: false, steps: [`未找到账号配置：${profileId}`] }
  if (store.activeId === target.id) return { ok: true, steps: [`当前已在账号 ${target.userId || target.id}，无需切换。`] }

  const previousActiveId = store.activeId
  const previousActive = store.profiles.find((p) => p.id === previousActiveId) ?? store.profiles.find((p) => p.id === 'system')
  await fenceAccountSessions()
  store.activeId = target.id
  target.lastUsedAt = Date.now()
  writeAccountsStore(store)
  await writeActiveAccountMarker(accountProfileRoot(target))
  const auth = await readAuth(false)
  if (auth.state !== 'ok' || !auth.userId || (target.userId && auth.userId !== target.userId)) {
    store.activeId = previousActiveId
    writeAccountsStore(store)
    await writeActiveAccountMarker(accountProfileRoot(previousActive))
    invalidateAccountState(previousActive?.userId || null)
    const restored = await readAuth(false)
    observeAuthUser(restored.userId)
    return {
      ok: false,
      steps: [`切换到账号 ${target.userId || target.id} 失败：${auth.detail || '目标账号会话不可用'}。已恢复原账号；该账号的登录可能已过期，请重新添加该账号。`]
    }
  }
  target.userId = auth.userId
  try { writeAccountsStore(store) } catch { /* metadata refresh is best effort */ }
  invalidateAccountState(auth.userId)
  await run(DOUBAO_EXE, ['model', 'list', '--json'], 60000, activeCliEnv())
  statusCache = null
  const next = publishLogin({
    state: 'signed-in',
    message: `已快速切换到用户 ${auth.userId}（无需扫码）。旧账号会话已隔离，请新建聊天使用当前账号。`,
    qrAsset: null,
    startedAt: null
  })
  try { api?.panels.post('doubao.changed', await buildStatus(true)) } catch { /* panel may be closed */ }
  try { api?.panels.post('doubao.usageChanged', await buildUsage(true)) } catch { /* panel may be closed */ }
  return {
    ok: true,
    steps: [`已快速切换到用户 ${auth.userId}（无需扫码）；旧账号会话已隔离。`, '请在 Orca 中新建聊天继续使用当前账号。'],
    data: { profileId: target.id, userId: auth.userId, loginMessage: next.message }
  }
}

async function switchAccount(): Promise<DoubaoLoginState> {
  if (loginProcess) await stopLogin('cancelled', '已取消上一轮登录。')
  const before = await readAuth(false)
  switchSourceUserId = before.state === 'ok' ? before.userId : lastAuthUserId
  await fenceAccountSessions()
  statusCache = null
  const result = await run(DOUBAO_EXE, ['logout'], 30000, activeCliEnv())
  if (!result.ok) {
    switchSourceUserId = null
    return publishLogin({
      state: 'failed',
      message: `官方退出登录失败，未继续换号：${result.text || '命令失败'}。原账号可能仍有效；请点刷新确认，必要时重新登录原账号。`,
      qrAsset: null,
      startedAt: null
    })
  }
  return startLogin()
}

/** Narrow integration hooks for the repository's fake-CLI tests. */
export const testHooks = {
  loginState: (): DoubaoLoginState => loginState,
  startLogin,
  startAddAccountLogin,
  stopLogin,
  switchAccount,
  activateAccount,
  accountsStore: readAccountsStore,
  activeCliEnv,
  cliEnvForRoot,
  clearLoginQr,
  qrPathFromOutput,
  publishQr,
  readAuth,
  buildUsage,
  runtimeHealth,
  fenceAccountSessions
}

export default function activate(orca: OrcaWorkerApi): void {
  api = orca
  orca.panels.handle('doubao.status', async (input) => buildStatus(input?.force === true))
  orca.panels.handle('doubao.usage', async (input) => {
    const usage = await buildUsage(input?.force === true)
    try {
      orca.panels.post('doubao.usageChanged', usage)
    } catch {
      // No panel is subscribed right now.
    }
    return usage
  })
  orca.panels.handle('doubao.login.state', async () => loginState)
  orca.panels.handle('doubao.login.start', async () => startLogin())
  orca.panels.handle('doubao.login.cancel', async () => stopLogin('cancelled', '已取消本次登录；未对现有已登录账号执行退出。'))
  orca.panels.handle('doubao.login.refresh', async () => {
    const wasAdd = loginContext?.addAccount === true
    if (loginProcess) await stopLogin('cancelled', '正在刷新二维码…')
    return wasAdd ? startAddAccountLogin() : startLogin()
  })
  orca.panels.handle('doubao.account.switch', async ({ confirmed }) => {
    if (confirmed !== true) throw new Error('换号必须由面板明确确认')
    return switchAccount()
  })
  orca.panels.handle('doubao.account.add', async () => startAddAccountLogin())
  orca.panels.handle('doubao.account.activate', async ({ profileId, confirmed }) => {
    if (confirmed !== true) throw new Error('切换账号必须由面板明确确认')
    const result = await activateAccount(profileId, true)
    if (!result.ok) {
      try { orca.panels.post('doubao.changed', await buildStatus(true)) } catch { /* panel may be closed */ }
    }
    orca.log(result.steps.join(' | '))
    return result
  })

  orca.commands.register('doubao.check', async () => {
    const s = await buildStatus(true)
    return [
      `豆包 CLI：${s.cli.exists ? '已安装' : '缺失'}（${s.cli.path}）`,
      `插件：${s.env.pluginVersion}；官方运行时硬链接：${s.runtime.state === 'ok' ? '未发现' : s.runtime.linked.map((item) => `${item.path} nlink=${item.links}`).join('，')}`,
      `登录：${s.auth.state} - ${s.auth.detail}`,
      `账号配置：${s.accounts.profiles.length} 个；当前 ${s.accounts.profiles.find((p) => p.active)?.userId ?? '未登录'}（${s.accounts.supported ? '支持快速切换' : '仅退出重登'}）`,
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
  disposers.push(() => clearInterval(usageTimer))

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
  if (loginTimer) { clearTimeout(loginTimer); loginTimer = null }
  if (loginProcess && loginProcess.exitCode === null) {
    try { loginProcess.kill() } catch { /* only our own login child */ }
  }
  loginProcess = null
  clearLoginQr()
  api = null
  statusCache = null
  usageCache = null
}
