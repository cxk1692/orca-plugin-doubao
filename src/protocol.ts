// The panel <-> worker contract for the Doubao ACP Bridge plugin.
export type DoubaoStatus = {
  checkedAt: number
  env: {
    cwd: string
    node: string
    platform: string
    arch: string
    pluginDir: string
    shimDir: string
  }
  cli: { path: string; exists: boolean }
  auth: { state: 'ok' | 'failed' | 'unknown'; detail: string }
  shim: { path: string; exists: boolean; bytes: number; bundled: boolean }
  bridge: {
    dbPath: string
    dbExists: boolean
    override: string | null
    active: boolean
    note: string
  }
  effort: {
    current: string
    path: string
    note: string
  }
  shimLog: { path: string; exists: boolean; tail: string[] }
  /** 近 24 小时桥接看门狗统计：卡顿、超时中止、子进程重启 */
  health: {
    state: 'ok' | 'warn' | 'error'
    summary: string
    stalls: number
    timeouts: number
    restarts: number
    last: string
  }
}

export type DoubaoAction = { ok: boolean; steps: string[]; data?: Record<string, unknown> }

export type DoubaoUsage = {
  checkedAt: number
  ok: boolean
  error?: string
  quota: {
    remaining: number
    packageRemaining: number
    giftRemaining: number
    packageTotal: number
    packageUsed: number
    packageUsedPercent: number
    plan: string
    resetAt: number | null
    buckets: Array<{ name: string; total: number; used: number; percent: number; endAt: number | null }>
  }
  spend: {
    points: number
    entries: number
    from: number | null
    to: number | null
    hasMore: boolean
    today: number
    /** Today's points grouped by model, newest snapshot at read time. */
    todayByModel: Array<{ name: string; points: number }>
    /** Last 30 local days, oldest first, including zero-use days. */
    daily: Array<{ date: string; points: number }>
    peak: number
    /** Newest point-consuming entries, capped by the worker for the detail table. */
    recent: Array<{ at: number; model: string; points: number }>
    byModel: Array<{ name: string; points: number }>
    bySource: Array<{ name: string; points: number }>
  }
  tokenNote: string
}

export {}

declare module 'orca' {
  interface PluginRequests {
    /** Full status: CLI, login, shim, the settings override and the log tail. `force` skips the 30 s cache. */
    'doubao.status': { input?: { force?: boolean }; output: DoubaoStatus }
    /** Copy the bundled shim and point Orca's `agentCmdOverrides.kimi` at it (restart Orca to apply). */
    'doubao.install': { output: DoubaoAction }
    /** Remove `agentCmdOverrides.kimi` so Orca's original Kimi CLI comes back after a restart. */
    'doubao.restore': { output: DoubaoAction }
    /** Read the last lines of shim.log. */
    'doubao.logs': { input?: { lines?: number }; output: { text: string } }
    /** Doubao subscription quota and recent point spend. */
    'doubao.usage': { input?: { force?: boolean }; output: DoubaoUsage }
    /** Write the reasoning effort the shim applies before the next prompt. */
    'doubao.effort.set': { input: { effort: string }; output: DoubaoAction }
  }
  interface PluginPanelEvents {
    'doubao.changed': DoubaoStatus
    'doubao.usageChanged': DoubaoUsage
  }
}
