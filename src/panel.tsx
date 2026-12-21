// Doubao ACP Bridge panel: status, one-click install/repair, rollback, logs.
// No build step: Orca strips types and compiles JSX when the panel loads.
import { atom, Badge, Box, Button, Card, Collapsible, Heading, Image, plugin, read, Row, set, shell, Spinner, Stack, Table, Text, type PanelContext } from 'orca'
import type { DoubaoLoginState, DoubaoStatus, DoubaoUsage } from './protocol'

const status = atom<DoubaoStatus | null>(null)
const usage = atom<DoubaoUsage | null>(null)
const busy = atom<string | null>(null)
const message = atom<string>('')
const logs = atom<string>('')
const confirmingRestore = atom<boolean>(false)
const modelRange = atom<'today' | '30d'>('30d')
const detailOpen = atom<boolean>(false)
const login = atom<DoubaoLoginState | null>(null)
const confirmingSwitch = atom<boolean>(false)
const confirmingActivate = atom<string | null>(null)

function tone(ok: boolean): 'success' | 'danger' {
  return ok ? 'success' : 'danger'
}

async function refresh(force = true): Promise<void> {
  set(busy, 'refresh')
  try {
    set(status, await plugin.request('doubao.status', { force }))
    set(message, '')
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  } finally {
    set(busy, null)
  }
}

async function refreshUsage(force = true, signal?: AbortSignal): Promise<void> {
  try {
    set(usage, await plugin.request('doubao.usage', { force }, signal ? { signal } : undefined))
  } catch (error) {
    if (signal?.aborted) return
    set(message, error instanceof Error ? error.message : String(error))
  }
}

async function loginAction(name: 'doubao.login.start' | 'doubao.login.cancel' | 'doubao.login.refresh'): Promise<void> {
  set(busy, name)
  try {
    set(login, await plugin.request(name))
    set(status, await plugin.request('doubao.status', { force: true }))
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  } finally {
    set(busy, null)
  }
}

async function addAccount(): Promise<void> {
  set(confirmingActivate, null)
  set(busy, 'account-add')
  try {
    set(login, await plugin.request('doubao.account.add'))
    set(status, await plugin.request('doubao.status', { force: false }))
  } catch (error) {
    set(message, `添加账号未完成：${error instanceof Error ? error.message : String(error)}`)
  } finally {
    set(busy, null)
  }
}

async function activateProfile(profileId: string, label: string): Promise<void> {
  if (read(confirmingActivate) !== profileId) {
    set(confirmingActivate, profileId)
    set(confirmingSwitch, false)
    set(message, `再点一次确认切换到 ${label}：切换会中断当前豆包 CLI 任务并隔离旧会话；不用重新扫码，但旧聊天不会迁移，请切换成功后新建聊天。`)
    return
  }
  set(confirmingActivate, null)
  set(busy, `account-activate:${profileId}`)
  try {
    set(usage, null)
    const result = await plugin.request('doubao.account.activate', { profileId, confirmed: true }, { timeoutMs: 60_000 })
    set(message, result.steps.join('\n'))
    set(login, await plugin.request('doubao.login.state'))
    set(status, await plugin.request('doubao.status', { force: true }))
    set(usage, await plugin.request('doubao.usage', { force: true }))
  } catch (error) {
    set(message, `切换账号未完成：${error instanceof Error ? error.message : String(error)}`)
  } finally {
    set(busy, null)
  }
}

async function switchAccount(): Promise<void> {
  if (!read(confirmingSwitch)) {
    set(confirmingSwitch, true)
    set(confirmingActivate, null)
    set(message, '再点一次确认退出并重登：官方 logout 会中断当前豆包 CLI 任务并退出当前账号，随后必须重新扫码；已添加的其他账号配置仍会保留，可改用“切换”免扫码切换。旧聊天不会迁移，请在成功后新建聊天。')
    return
  }
  set(confirmingSwitch, false)
  set(busy, 'switch')
  try {
    set(usage, null)
    set(login, await plugin.request('doubao.account.switch', { confirmed: true }, { timeoutMs: 120_000 }))
    set(status, await plugin.request('doubao.status', { force: true }))
    set(usage, await plugin.request('doubao.usage', { force: true }))
  } catch (error) {
    set(message, `换号未完成：${error instanceof Error ? error.message : String(error)}。请点“登录 CLI”恢复登录。`)
  } finally {
    set(busy, null)
  }
}

async function openOfficialUsage(): Promise<void> {
  try {
    const result = await shell.openExternal('https://www.doubao.com/chat/')
    if (!result.opened) set(message, `未打开官方页面：${result.reason ?? '已取消'}`)
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  }
}

async function install(): Promise<void> {
  set(busy, 'install')
  try {
    const result = await plugin.request('doubao.install')
    set(message, result.steps.join('\n'))
    set(status, await plugin.request('doubao.status', { force: true }))
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  } finally {
    set(busy, null)
  }
}

async function restore(): Promise<void> {
  if (!read(confirmingRestore)) {
    set(confirmingRestore, true)
    set(message, '再点一次确认回滚：这会删除 Kimi 槽位接管，重启 Orca 后 Kimi 恢复正常。')
    return
  }
  set(confirmingRestore, false)
  set(busy, 'restore')
  try {
    const result = await plugin.request('doubao.restore')
    set(message, result.steps.join('\n'))
    set(status, await plugin.request('doubao.status', { force: true }))
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  } finally {
    set(busy, null)
  }
}

async function showLogs(): Promise<void> {
  set(busy, 'logs')
  try {
    const result = await plugin.request('doubao.logs', { lines: 40 })
    set(logs, result.text || '（暂无日志）')
  } catch (error) {
    set(message, error instanceof Error ? error.message : String(error))
  } finally {
    set(busy, null)
  }
}

type ChartTone = 'accent' | 'success' | 'warning' | 'danger' | 'neutral'
type ChartFill = ChartTone | 'none'

function dayTone(points: number, peak: number): ChartFill {
  if (points <= 0) return 'none'
  const ratio = points / (peak > 0 ? peak : 1)
  if (ratio >= 0.8) return 'danger'
  if (ratio >= 0.5) return 'warning'
  if (ratio >= 0.25) return 'success'
  return 'accent'
}

function UsageDailyChart({ spend }: { spend: DoubaoUsage['spend'] }) {
  const max = spend.peak > 0 ? spend.peak : 1
  const first = spend.daily[0]?.date.slice(5).replace('-', '/') ?? ''
  const last = spend.daily[spend.daily.length - 1]?.date.slice(5).replace('-', '/') ?? ''
  return (
    <Stack gap="xs">
      <Row justify="between">
        <Text muted size="xs">每日消耗（点）</Text>
        <Text muted size="xs">峰值 {spend.peak.toFixed(2)}</Text>
      </Row>
      <Box direction="row" align="end" gap="xs" height={64} background="muted" radius="md">
        {spend.daily.map((day) => (
          <Box
            key={day.date}
            grow
            height={day.points > 0 ? Math.max(2, Math.round((day.points / max) * 60)) : 0}
            background={dayTone(day.points, max)}
            radius="sm"
          />
        ))}
      </Box>
      <Row justify="between">
        <Text muted size="xs">{first}</Text>
        <Text muted size="xs">{last}</Text>
      </Row>
      <Row gap="xs" align="center">
        {(['accent', 'success', 'warning', 'danger'] as const).map((tone) => (
          <Box key={tone} width={6} height={6} radius="sm" background={tone} />
        ))}
        <Text muted size="xs">低 → 高（相对峰值）</Text>
      </Row>
    </Stack>
  )
}

type ModelSlice = { name: string; points: number; tone: ChartTone }

function modelSlices(models: DoubaoUsage['spend']['byModel']): ModelSlice[] {
  const palette = ['accent', 'success', 'warning', 'danger'] as const
  const total = models.reduce((sum, model) => sum + model.points, 0)
  if (total <= 0) return []
  const slices: ModelSlice[] = models
    .filter((model) => model.points > 0)
    .slice(0, 4)
    .map((model, index) => ({ name: model.name || '未命名', points: model.points, tone: palette[index] }))
  const rest = models.slice(4).reduce((sum, model) => sum + model.points, 0)
  if (rest > 0) slices.push({ name: '其他', points: rest, tone: 'neutral' })
  return slices
}

/** Detail tables behind the charts: daily totals, model totals, and recent entries. */
function UsageDetail({ spend, models, label }: { spend: DoubaoUsage['spend']; models: DoubaoUsage['spend']['byModel']; label: string }) {
  const total = models.reduce((sum, model) => sum + model.points, 0)
  const dayRows = [...spend.daily].reverse().map((day) => ({
    key: day.date,
    cells: {
      date: day.date.slice(5).replace('-', '/'),
      points: day.points.toFixed(2),
      share: spend.points > 0 ? `${((day.points / spend.points) * 100).toFixed(1)}%` : '—'
    }
  }))
  const modelRows = models
    .filter((model) => model.points > 0)
    .map((model, index) => ({
      key: `${model.name}-${index}`,
      cells: {
        model: model.name || '未命名',
        points: model.points.toFixed(2),
        share: total > 0 ? `${((model.points / total) * 100).toFixed(1)}%` : '—'
      }
    }))
  const recentRows = (spend.recent ?? []).map((entry, index) => ({
    key: `${entry.at}-${index}`,
    cells: {
      time: new Date(entry.at).toLocaleString('zh-CN', { month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' }),
      model: entry.model || '未命名',
      points: entry.points.toFixed(2)
    }
  }))
  return (
    <Stack gap="md">
      <Stack gap="xs">
        <Row justify="between" align="center">
          <Text size="sm" weight="semibold">每日用量</Text>
          <Text muted size="xs">近 30 天合计 {spend.points.toFixed(2)} 点</Text>
        </Row>
        <Table
          label="每日用量明细"
          columns={[
            { key: 'date', label: '日期', width: 'sm' },
            { key: 'points', label: '点数', width: 'sm', align: 'end' },
            { key: 'share', label: '占比', width: 'sm', align: 'end', hideBelow: 'sm' }
          ]}
          rows={dayRows}
          maxHeight="md"
          emptyText="暂无每日明细"
        />
      </Stack>
      <Stack gap="xs">
        <Row justify="between" align="center">
          <Text size="sm" weight="semibold">按模型（{label}）</Text>
          <Text muted size="xs">合计 {total.toFixed(2)} 点</Text>
        </Row>
        <Table
          label="按模型用量明细"
          columns={[
            { key: 'model', label: '模型' },
            { key: 'points', label: '点数', width: 'sm', align: 'end' },
            { key: 'share', label: '占比', width: 'sm', align: 'end', hideBelow: 'sm' }
          ]}
          rows={modelRows}
          maxHeight="md"
          emptyText={`暂无${label}模型明细`}
        />
      </Stack>
      <Stack gap="xs">
        <Row justify="between" align="center">
          <Text size="sm" weight="semibold">最近记录</Text>
          <Text muted size="xs">最多显示 80 条</Text>
        </Row>
        <Table
          label="最近用量记录"
          columns={[
            { key: 'time', label: '时间', width: 'sm' },
            { key: 'model', label: '模型' },
            { key: 'points', label: '点数', width: 'sm', align: 'end' }
          ]}
          rows={recentRows}
          maxHeight="md"
          emptyText="暂无用量记录"
        />
      </Stack>
    </Stack>
  )
}

/** A compact pixel pie/donut: no prototype chart component is exposed by Orca panels. */
function ModelPie({ models, label }: { models: DoubaoUsage['spend']['byModel']; label: string }) {
  const slices = modelSlices(models)
  if (slices.length === 0) return <Text muted size="xs">暂无{label}模型明细</Text>
  const total = slices.reduce((sum, slice) => sum + slice.points, 0)
  const radius = 7.2
  const inner = 0.6
  const rows: any[] = []
  for (let row = 0; row < 15; row++) {
    const cells: any[] = []
    for (let col = 0; col < 15; col++) {
      const x = col - 7
      const y = row - 7
      const distance = Math.sqrt(x * x + y * y)
      let fill: ChartFill = 'none'
      if (distance <= radius && distance >= inner) {
        const angle = Math.atan2(y, x) < 0 ? Math.atan2(y, x) + Math.PI * 2 : Math.atan2(y, x)
        let cursor = 0
        for (const slice of slices) {
          cursor += (slice.points / total) * Math.PI * 2
          if (angle <= cursor + 1e-9) {
            fill = slice.tone
            break
          }
        }
      }
      cells.push(<Box key={`${row}-${col}`} width={5} height={5} radius="none" background={fill} />)
    }
    rows.push(
      <Box key={row} direction="row" gap="none">
        {cells}
      </Box>
    )
  }
  return (
    <Row gap="md" align="start">
      <Box
        direction="column"
        align="center"
        justify="center"
        width={80}
        height={80}
        radius="full"
        border="neutral"
        background="muted"
        shrink={false}
      >
        <Stack gap="none">{rows}</Stack>
      </Box>
      <Stack gap="xs">
        {slices.map((slice) => (
          <Row key={slice.name} gap="xs" align="center">
            <Box width={8} height={8} radius="sm" background={slice.tone} />
            <Box grow>
              <Text size="xs" tone={slice.tone} truncate>
                {slice.name}
              </Text>
            </Box>
            <Text muted size="xs">
              {slice.points.toFixed(2)} 点
            </Text>
            <Text muted size="xs">
              {((slice.points / total) * 100).toFixed(1)}%
            </Text>
          </Row>
        ))}
      </Stack>
    </Row>
  )
}

export function setup(ctx: PanelContext): void {
  ctx.subscriptions.push(plugin.on('doubao.changed', (payload) => set(status, payload)))
  ctx.subscriptions.push(plugin.on('doubao.usageChanged', (payload) => set(usage, payload)))
  ctx.subscriptions.push(plugin.on('doubao.loginChanged', (payload) => set(login, payload)))
  void refresh(false)
  void refreshUsage(false)
  void plugin.request('doubao.login.state').then((value) => set(login, value)).catch(() => undefined)
  // The worker caches usage for 5 minutes, so a one-minute tick keeps the
  // visible panel within one cache window without hitting the quota API on
  // every tick. Hidden panels are skipped.
  const usageTimer = setInterval(() => {
    if (ctx.signal.aborted || !read(ctx.visible)) return
    void refreshUsage(false, ctx.signal)
  }, 60_000)
  ctx.subscriptions.push({ dispose: () => clearInterval(usageTimer) })
}

export default function Panel() {
  const s = read(status)
  const u = read(usage)
  const b = read(busy)
  const note = read(message)
  const logText = read(logs)
  const confirming = read(confirmingRestore)
  const mr = read(modelRange)
  const detail = read(detailOpen)
  const loginInfo = read(login)
  const switchConfirm = read(confirmingSwitch)
  const activateConfirm = read(confirmingActivate)
  const ready = s !== null && s.bridge.active && s.auth.state === 'ok'

  return (
    <Stack gap="md">
      <Row justify="between">
        <Heading level={2}>豆包 ACP</Heading>
        <Badge tone={s === null ? 'neutral' : tone(ready)}>{s === null ? '检查中' : ready ? '就绪' : '需要安装'}</Badge>
      </Row>

      {s === null ? (
        <Spinner label="正在检查豆包 CLI 和 ACP 桥接" />
      ) : (
        <Stack gap="sm">
          <Card title="额度与用量">
            {u === null ? (
              <Spinner label="正在读取豆包额度" />
            ) : !u.ok ? (
              <Stack gap="xs">
                <Text muted size="xs">{u.error}</Text>
                <Text muted size="xs">{u.officialPath}</Text>
                <Row gap="xs" wrap>
                  <Button variant="ghost" icon="refresh" onPress={() => void refreshUsage(true)}>
                    重试
                  </Button>
                  <Button variant="ghost" onPress={() => void openOfficialUsage()}>
                    打开豆包官方页面
                  </Button>
                </Row>
              </Stack>
            ) : (
              <Stack gap="xs">
                {u.state === 'empty' ? (
                  <Stack gap="xs">
                    <Text muted size="xs">官方查询成功，但没有返回套餐/额度条目；这不等同于“无套餐”，请在官方订阅与额度管理页确认。</Text>
                    <Button variant="ghost" onPress={() => void openOfficialUsage()}>
                      打开豆包官方页面
                    </Button>
                  </Stack>
                ) : (
                  <Stack gap="xs">
                    <Row justify="between">
                      <Text size="sm">剩余额度</Text>
                      <Badge tone={u.quota.packageUsedPercent >= 95 ? 'danger' : u.quota.packageUsedPercent >= 80 ? 'warning' : 'success'}>
                        {u.quota.remaining.toLocaleString()}
                      </Badge>
                    </Row>
                    <Row justify="between">
                      <Text size="sm">套餐</Text>
                      <Text size="sm">
                        {u.quota.packageUsed.toLocaleString()} / {u.quota.packageTotal.toLocaleString()}（{Math.round(u.quota.packageUsedPercent)}% 已用）
                      </Text>
                    </Row>
                    <Row justify="between">
                      <Text size="sm">赠送额度</Text>
                      <Text size="sm">剩余 {u.quota.giftRemaining.toLocaleString()}</Text>
                    </Row>
                    <Row justify="between">
                      <Text size="sm">套餐刷新</Text>
                      <Text muted size="xs">{u.quota.resetAt ? new Date(u.quota.resetAt).toLocaleString('zh-CN') : '未知'}</Text>
                    </Row>
                  </Stack>
                )}
                <Row justify="between">
                  <Text size="sm">近 30 天消耗</Text>
                  <Text size="sm">
                    {u.spend.points.toFixed(2)} 点 / {u.spend.entries} 条
                  </Text>
                </Row>
                {u.spend.daily.length > 0 ? <UsageDailyChart spend={u.spend} /> : <Text muted size="xs">暂无每日明细</Text>}
                <Row justify="between" align="center">
                  <Text muted size="xs">按模型点数与占比</Text>
                  <Row gap="xs">
                    <Button
                      size="sm"
                      variant={mr === 'today' ? 'solid' : 'ghost'}
                      onPress={() => set(modelRange, 'today')}
                    >
                      每日
                    </Button>
                    <Button
                      size="sm"
                      variant={mr === '30d' ? 'solid' : 'ghost'}
                      onPress={() => set(modelRange, '30d')}
                    >
                      近 30 天
                    </Button>
                  </Row>
                </Row>
                <ModelPie models={mr === 'today' ? u.spend.todayByModel : u.spend.byModel} label={mr === 'today' ? '每日' : '近 30 天'} />
                <Collapsible
                  title="用量明细"
                  description="每日、模型与最近记录"
                  open={detail}
                  onChange={(open) => set(detailOpen, open)}
                >
                  <UsageDetail
                    spend={u.spend}
                    models={mr === 'today' ? u.spend.todayByModel : u.spend.byModel}
                    label={mr === 'today' ? '每日' : '近 30 天'}
                  />
                </Collapsible>
                <Text muted size="xs">今日 {u.spend.today.toFixed(2)} 点</Text>
                <Text muted size="xs">{u.tokenNote}</Text>
                <Button variant="ghost" icon="refresh" onPress={() => void refreshUsage(true)} disabled={b !== null}>
                  刷新额度
                </Button>
              </Stack>
            )}
          </Card>

          <Card title="豆包 CLI">
            <Stack gap="xs">
              <Row justify="between">
                <Text size="sm">插件版本</Text>
                <Badge tone={s.env.pluginVersion.startsWith('0.3.') ? 'warning' : 'neutral'}>{s.env.pluginVersion}</Badge>
              </Row>
              {s.env.pluginVersion.startsWith('0.3.') ? (
                <Text muted size="xs">0.3.x 仍可能使用账号专属模型并保留旧会话；请从 Git 源升级到当前版后重新安装桥接。</Text>
              ) : null}
              <Row justify="between">
                <Text size="sm">可执行文件</Text>
                <Badge tone={tone(s.cli.exists)}>{s.cli.exists ? '已找到' : '缺失'}</Badge>
              </Row>
              <Text muted size="xs">{s.cli.path}</Text>
              <Row justify="between">
                <Text size="sm">官方运行时硬链接</Text>
                <Badge tone={s.runtime.state === 'ok' ? 'success' : 'danger'}>
                  {s.runtime.state === 'ok' ? '正常' : `发现 ${s.runtime.linked.length} 项`}
                </Badge>
              </Row>
              <Text muted size="xs">{s.runtime.note}</Text>
              {s.runtime.linked.map((item) => (
                <Text key={item.path} muted size="xs">{item.path}（链接数 {item.links}）</Text>
              ))}
              <Row justify="between">
                <Text size="sm">登录</Text>
                <Badge tone={s.auth.state === 'ok' ? 'success' : s.auth.state === 'failed' ? 'danger' : 'neutral'}>
                  {s.auth.state === 'ok' ? '已验证' : s.auth.state === 'failed' ? '失败' : '未知'}
                </Badge>
              </Row>
              <Text muted size="xs">{s.auth.detail}</Text>
              {s.auth.userId ? <Text muted size="xs">当前用户 ID：{s.auth.userId}</Text> : null}
              {loginInfo?.qrAsset ? (
                <Stack gap="xs">
                  <Image src={loginInfo.qrAsset} alt="豆包 CLI 登录二维码" size="md" fit="contain" rounded />
                  <Text muted size="xs">{loginInfo.message}</Text>
                </Stack>
              ) : loginInfo ? <Text muted size="xs">{loginInfo.message}</Text> : null}
              <Row gap="xs" wrap>
                <Button
                  variant="ghost"
                  onPress={() => void loginAction('doubao.login.start')}
                  disabled={b !== null || loginInfo?.state === 'starting' || loginInfo?.state === 'qr'}
                >
                  登录 CLI
                </Button>
                {loginInfo?.state === 'starting' || loginInfo?.state === 'qr' ? (
                  <Button variant="ghost" tone="danger" onPress={() => void loginAction('doubao.login.cancel')} disabled={b !== null}>
                    取消登录
                  </Button>
                ) : null}
                {loginInfo?.state === 'expired' || loginInfo?.state === 'failed' ? (
                  <Button variant="ghost" icon="refresh" onPress={() => void loginAction('doubao.login.refresh')} disabled={b !== null}>
                    刷新二维码
                  </Button>
                ) : null}
                <Button variant="ghost" tone={switchConfirm ? 'danger' : undefined} onPress={() => void switchAccount()} disabled={b !== null}>
                  {switchConfirm ? '确认退出并重登' : '退出并重登'}
                </Button>
              </Row>
              <Text muted size="xs">退出并重登需要重新扫码；已添加的账号会保留在“账号快速切换”中。插件不读取、复制或导出登录凭据。取消登录不会退出一个已登录账号。</Text>
            </Stack>
          </Card>

          <Card title="账号快速切换">
            <Stack gap="xs">
              <Text muted size="xs">{s.accounts.note}</Text>
              {s.accounts.profiles.map((account) => {
                const label = account.userId ? `用户 ${account.userId}` : account.kind === 'system' ? '默认账号' : '隔离账号'
                const activating = b === `account-activate:${account.id}`
                return (
                  <Row key={account.id} justify="between" align="center" gap="sm">
                    <Row gap="xs" align="center" wrap>
                      <Text size="sm">{label}</Text>
                      {account.active ? <Badge tone="success">当前</Badge> : null}
                      <Text muted size="xs">{account.kind === 'system' ? '默认目录' : '隔离目录'}</Text>
                    </Row>
                    {!account.active && s.accounts.supported ? (
                      <Row gap="xs" align="center">
                        <Button
                          size="sm"
                          variant="ghost"
                          tone={activateConfirm === account.id ? 'danger' : undefined}
                          onPress={() => void activateProfile(account.id, label)}
                          disabled={b !== null || loginInfo?.state === 'starting' || loginInfo?.state === 'qr'}
                        >
                          {activating ? '切换中…' : activateConfirm === account.id ? '确认切换' : '切换'}
                        </Button>
                        {activateConfirm === account.id ? (
                          <Button
                            size="sm"
                            variant="ghost"
                            onPress={() => {
                              set(confirmingActivate, null)
                              set(message, '')
                            }}
                            disabled={b !== null}
                          >
                            取消
                          </Button>
                        ) : null}
                      </Row>
                    ) : null}
                  </Row>
                )
              })}
              {s.accounts.supported ? (
                <Row gap="xs" wrap align="center">
                  <Button
                    variant="ghost"
                    onPress={() => void addAccount()}
                    disabled={b !== null || loginInfo?.state === 'starting' || loginInfo?.state === 'qr'}
                  >
                    {b === 'account-add' ? '启动中…' : '添加账号'}
                  </Button>
                  <Text muted size="xs">首次添加需扫码一次，不会退出当前账号；之后切换免扫码，只需切换本机账号配置目录并隔离旧会话。切换前请先结束当前任务，切换后请新建聊天。</Text>
                </Row>
              ) : null}
            </Stack>
          </Card>

          <Card title="桥接健康">
            <Stack gap="xs">
              <Row justify="between">
                <Text size="sm">看门狗状态</Text>
                <Badge tone={s.health.state === 'error' ? 'danger' : s.health.state === 'warn' ? 'warning' : 'success'}>
                  {s.health.state === 'error' ? '异常' : s.health.state === 'warn' ? '有告警' : '正常'}
                </Badge>
              </Row>
              <Text size="sm">{s.health.summary}</Text>
              <Row gap="sm" wrap>
                <Text muted size="xs">卡顿告警 {s.health.stalls}</Text>
                <Text muted size="xs">超时中止 {s.health.timeouts}</Text>
                <Text muted size="xs">CLI 重启 {s.health.restarts}</Text>
              </Row>
              {s.health.last ? <Text muted size="xs">{s.health.last}</Text> : null}
              <Text muted size="xs">
                卡住时对话里会先出现“⚠️ 桥接告警”，超过设定时间自动中止本回合并报错，不会再无限停在“正在发送…”。
              </Text>
            </Stack>
          </Card>

          <Card title="ACP 桥接">
            <Stack gap="xs">
              <Row justify="between">
                <Text size="sm">运行平台</Text>
                <Text muted size="xs">
                  {s.env.platform === 'darwin' ? 'macOS' : s.env.platform === 'win32' ? 'Windows' : s.env.platform} ({s.env.arch})
                </Text>
              </Row>
              <Row justify="between">
                <Text size="sm">Shim 二进制</Text>
                <Badge tone={tone(s.shim.exists)}>{s.shim.exists ? `${Math.round(s.shim.bytes / 1024)} KB` : '缺失'}</Badge>
              </Row>
              <Text muted size="xs">{s.shim.path}</Text>
              <Row justify="between">
                <Text size="sm">Kimi 槽位接管</Text>
                <Badge tone={tone(s.bridge.active)}>{s.bridge.active ? '已接管' : '未接管'}</Badge>
              </Row>
              <Text muted size="xs">{s.bridge.note}</Text>
              {s.bridge.override ? <Text muted size="xs">当前值: {s.bridge.override}</Text> : null}
              <Text muted size="xs">思考强度在输入框的“模型”按钮里选择，插件会把档位同步给豆包。</Text>
            </Stack>
          </Card>

          <Row gap="xs" wrap>
            <Button variant="ghost" icon="refresh" onPress={() => refresh(true)} disabled={b !== null}>
              刷新
            </Button>
            <Button icon="download" onPress={install} disabled={b !== null}>
              {b === 'install' ? '安装中…' : '安装 / 修复桥接'}
            </Button>
            <Button variant="ghost" icon="refresh" onPress={showLogs} disabled={b !== null}>
              日志
            </Button>
            <Button variant="ghost" tone="danger" icon="delete" onPress={restore} disabled={b !== null}>
              {confirming ? '确认回滚' : '回滚'}
            </Button>
          </Row>

          {note ? (
            <Text muted size="xs">
              {note}
            </Text>
          ) : null}

          {logText ? (
            <Card title="shim.log（末尾）">
              <Text size="xs">{logText}</Text>
            </Card>
          ) : null}

          <Text muted size="xs">
            Orca 里的 Kimi 对话实际通过 ACP 调用豆包 CLI，并使用你的豆包账号额度。安装或修改桥接后需要重启 Orca。
          </Text>
        </Stack>
      )}
    </Stack>
  )
}
