import assert from 'node:assert/strict'
import { existsSync, linkSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join, resolve } from 'node:path'

const fake = process.argv[2]
assert.ok(fake, 'fake CLI path is required')
const root = mkdtempSync(join(tmpdir(), 'doubao-usage-test-'))
const auth = join(root, 'custom-cli-config', 'Profile 10', 'auth-state')
const usageRoot = process.platform === 'win32' ? join(root, 'doubao-acp') : join(root, '.doubao-acp')
const cookie = join(usageRoot, 'doubao-cookie.txt')

process.env.DOUBAO_ACP_CLI_EXE = resolve(fake)
process.env.FAKE_AUTH_FILE = auth
process.env.FAKE_AUTH_USER_ID = '42'
process.env.LOCALAPPDATA = root
process.env.HOME = root
process.env.APPDATA = join(root, 'roaming')
process.env.DOUBAO_CLI_LOGIN_ROOT = dirname(auth)
mkdirSync(dirname(auth), { recursive: true })
mkdirSync(dirname(cookie), { recursive: true })
writeFileSync(auth, 'signed-in')
writeFileSync(cookie, 'sessionid=plugin-owned-test-authorization')

let holdOverview = false
let releaseOverview = null
let overviewStarted = null
let markOverviewStarted = null
let overviewUserId = '84'
let passportOwnerId
let overviewOmitsUserId = false

function json(data) {
  return new Response(JSON.stringify({ code: 0, data }), {
    status: 200,
    headers: { 'content-type': 'application/json' }
  })
}

globalThis.fetch = async (url) => {
  const target = String(url)
  if (target.includes('/passport/account/info/v2')) {
    const owner = passportOwnerId !== undefined ? passportOwnerId : overviewUserId
    return new Response(JSON.stringify({
      message: 'success',
      data: owner ? { user_id: owner, user_id_str: owner } : {}
    }), { status: 200, headers: { 'content-type': 'application/json' } })
  }
  if (target.includes('/subscription/overview/')) {
    const responseId = overviewUserId
    markOverviewStarted?.()
    if (holdOverview) await new Promise((resolveWait) => { releaseOverview = resolveWait })
    // Official overview response has no user_id at data root (real Doubao shape).
    void responseId
    return json({
      ...(overviewOmitsUserId ? {} : { user_id: responseId }),
      current_subscription: { display: { short_name: 'Test' }, merchant_user_id: '90000000000001' },
      quota_balance_overview: {
        total_remaining_amount: '8',
        top_items: [{ display_name: 'Test', total_amount: '10', used_amount: '2', used_percent: 20 }],
        summaries: [{ category: 1, remaining_amount: '8', title: 'Test' }]
      }
    })
  }
  if (target.includes('/usage/timeline/')) return json({ entries: [], has_more: false })
  throw new Error(`unexpected fetch: ${url}`)
}

const worker = await import('../src/worker.ts')
const { testHooks } = worker

async function waitFor(predicate, message, timeout = 5000) {
  const deadline = Date.now() + timeout
  while (Date.now() < deadline) {
    if (predicate()) return
    await new Promise((resolveWait) => setTimeout(resolveWait, 20))
  }
  throw new Error(message)
}

try {
  const runtimeRoot = join(root, 'runtime')
  const runtimeExe = join(runtimeRoot, process.platform === 'win32' ? 'doubao.exe' : 'doubao')
  mkdirSync(runtimeRoot, { recursive: true })
  writeFileSync(runtimeExe, 'fake-runtime')
  linkSync(runtimeExe, join(root, 'runtime-hardlink-copy'))
  const runtime = testHooks.runtimeHealth(runtimeRoot)
  assert.equal(runtime.state, 'hardlinked')
  assert.equal(runtime.linked[0].links, 2)

  // An unbound authorization must identify the same account as the verified
  // CLI before the worker persists any binding or quota data.
  const wrongAuthorization = await testHooks.buildUsage(true)
  assert.equal(wrongAuthorization.state, 'unavailable')
  assert.match(wrongAuthorization.error, /与当前已验证 CLI 用户 42 不一致/)
  overviewUserId = '42'

  const first = await testHooks.buildUsage(true)
  assert.equal(first.ok, true, first.error)
  const bindingPath = join(usageRoot, 'doubao-usage-binding.json')
  const binding = JSON.parse(readFileSync(bindingPath, 'utf8'))
  assert.equal(binding.cliUserId, '42')
  assert.equal(binding.cookieSha256.length, 64)
  for (const id of ['84', null]) {
    overviewUserId = id
    assert.equal((await testHooks.buildUsage(true)).state, 'unavailable')
    assert.equal((await testHooks.buildUsage(false)).state, 'unavailable')
  }
  overviewUserId = '42'

  // A newer rejection must also prevent a delayed, previously matching
  // overview from restoring the cache under the same CLI identity.
  holdOverview = true
  overviewStarted = new Promise((resolveWait) => { markOverviewStarted = resolveWait })
  const delayed = testHooks.buildUsage(true)
  await overviewStarted
  holdOverview = false
  overviewUserId = '84'
  assert.equal((await testHooks.buildUsage(true)).state, 'unavailable')
  releaseOverview()
  assert.equal((await delayed).state, 'unavailable')
  assert.equal((await testHooks.buildUsage(false)).state, 'unavailable')
  overviewUserId = '42'

  // A same-account logout/login rotates live sessions but keeps quota usable.
  await testHooks.fenceAccountSessions()
  const sameAccount = await testHooks.buildUsage(true)
  assert.equal(sameAccount.ok, true, sameAccount.error)

  // A genuinely different CLI account must never reuse account 42's Cookie.
  process.env.FAKE_AUTH_USER_ID = '84'
  const switched = await testHooks.buildUsage(true)
  assert.equal(switched.state, 'unavailable')
  assert.match(switched.error, /用户 42|另一个已验证 CLI 账号/)

  // Returning to the bound account automatically restores quota reads.
  process.env.FAKE_AUTH_USER_ID = '42'
  const returned = await testHooks.buildUsage(true)
  assert.equal(returned.ok, true, returned.error)

  // Replacing the legacy authorization is not an automatic renewal path. Its
  // fingerprint must not silently inherit the old account binding.
  writeFileSync(cookie, 'sessionid=rotated-test-authorization')
  const rotatedAuthorization = await testHooks.buildUsage(false)
  assert.equal(rotatedAuthorization.state, 'unavailable')
  assert.match(rotatedAuthorization.error, /旧网页授权已绑定|不会跨号复用/)
  writeFileSync(cookie, 'sessionid=plugin-owned-test-authorization')

  // A request started under 42 cannot commit after a concurrent switch to 84.
  holdOverview = true
  overviewStarted = new Promise((resolveWait) => { markOverviewStarted = resolveWait })
  const oldRequest = testHooks.buildUsage(true)
  await overviewStarted
  process.env.FAKE_AUTH_USER_ID = '84'
  const newAccount = await testHooks.buildUsage(true)
  assert.equal(newAccount.state, 'unavailable')
  holdOverview = false
  releaseOverview()
  const stale = await oldRequest
  assert.equal(stale.state, 'unavailable')
  assert.match(stale.error, /丢弃旧请求结果/)

  // Exercise the real panel/status-bar publication path. This uses only the
  // absolute fake CLI and Node APIs: PATH deliberately contains no Python or
  // helper executable, and the CLI config root is a non-default "Profile 10".
  const oldPath = process.env.PATH
  process.env.PATH = ''
  process.env.FAKE_AUTH_USER_ID = '42'
  overviewUserId = '42'
  const handlers = new Map()
  const posts = []
  const statusUpdates = []
  const fakeApi = {
    settings: { get: async () => '' },
    panels: {
      handle(name, handler) { handlers.set(name, handler) },
      post(event, payload) { posts.push({ event, payload }) }
    },
    host: {
      async call(method, params) {
        if (method === 'statusBar.update') statusUpdates.push(params)
        return undefined
      }
    },
    commands: { register() {} },
    log() {}
  }
  const lastQuotaStatus = () => statusUpdates.filter((entry) => entry.id === 'doubao-quota').at(-1)
  worker.default(fakeApi)
  await testHooks.pushUsageStatus(true)
  await waitFor(() => lastQuotaStatus()?.text === '豆包 8', 'initial quota was not published')
  assert.equal(lastQuotaStatus().text, '豆包 8')
  assert.equal(posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1).payload.ok, true)

  // An external CLI switch is discovered by the same identity probe used by
  // the monitor. Merely checking status must immediately withdraw both panel
  // and status-bar quota before the old web authorization can be considered.
  process.env.FAKE_AUTH_USER_ID = '84'
  await handlers.get('doubao.status')({ force: true })
  await waitFor(
    () => lastQuotaStatus()?.text === '豆包 —' && posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1)?.payload?.ok === false,
    'external account switch did not withdraw the status-bar quota'
  )
  const switchedPost = posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1).payload
  assert.equal(switchedPost.ok, false)
  assert.match(switchedPost.error, /旧账号额度已撤下|另一个已验证 CLI 账号/)

  // A logged-in response without a stable user id is also unsafe: do not keep
  // displaying whichever account happened to be cached previously.
  process.env.FAKE_AUTH_STATUS_MODE = 'no-user-id'
  await handlers.get('doubao.status')({ force: true })
  await waitFor(
    () => /没有返回可核对的用户 ID/.test(posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1)?.payload?.error ?? ''),
    'unknown CLI identity did not withdraw the panel quota'
  )
  assert.equal(lastQuotaStatus().text, '豆包 —')

  // Once the original identity is verified again, a forced refresh restores
  // its bound quota without Python, elevation, or a Default-profile lookup.
  delete process.env.FAKE_AUTH_STATUS_MODE
  process.env.FAKE_AUTH_USER_ID = '42'
  await testHooks.checkActiveIdentity()
  await waitFor(
    () => posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1)?.payload?.ok === true,
    'verified identity did not refresh quota'
  )
  assert.equal(lastQuotaStatus().text, '豆包 8')
  process.env.FAKE_AUTH_STATUS_MODE = 'unknown'
  await handlers.get('doubao.usage')({ force: true })
  assert.equal(lastQuotaStatus().text, '豆包 —')
  delete process.env.FAKE_AUTH_STATUS_MODE
  await handlers.get('doubao.usage')({ force: true })
  assert.equal(lastQuotaStatus().text, '豆包 8')
  // The delayed panel RPC must not republish quota after the monitor has
  // cleared both surfaces, even when no manual refresh follows the switch.
  holdOverview = true
  overviewStarted = new Promise((resolveWait) => { markOverviewStarted = resolveWait })
  const latePanel = handlers.get('doubao.usage')({ force: true })
  await overviewStarted
  process.env.FAKE_AUTH_USER_ID = '84'
  await testHooks.checkActiveIdentity()
  holdOverview = false
  releaseOverview()
  assert.equal((await latePanel).ok, false)
  assert.equal(lastQuotaStatus().text, '豆包 —')
  assert.equal(posts.filter((entry) => entry.event === 'doubao.usageChanged').at(-1).payload.ok, false)
  process.env.PATH = oldPath

  // Explicit cookie binding via doubao.usage.cookie.set: mismatched cookie is
  // rejected without touching the file; matching cookie (with "Cookie: " header
  // prefix pasted) is normalized, bound and restores quota.
  process.env.FAKE_AUTH_USER_ID = '42'
  overviewUserId = '42'
  passportOwnerId = '54349476678044'
  const savedBefore = readFileSync(cookie, 'utf8')
  const rejectedSet = await handlers.get('doubao.usage.cookie.set')({ cookie: 'Cookie: sessionid=belongs-to-other-account' })
  assert.equal(rejectedSet.ok, false)
  assert.equal(readFileSync(cookie, 'utf8'), savedBefore, 'mismatched cookie must never overwrite plugin cookie file')
  const invalidSet = await handlers.get('doubao.usage.cookie.set')({ cookie: 'not-a-cookie' })
  assert.equal(invalidSet.ok, false)
  assert.equal(readFileSync(cookie, 'utf8'), savedBefore)

  process.env.FAKE_AUTH_USER_ID = '84'
  overviewUserId = '84'
  passportOwnerId = '84'
  const savedOk = await handlers.get('doubao.usage.cookie.set')({ cookie: 'Cookie: sessionid=account-84-web-cookie' })
  assert.equal(savedOk.ok, true, savedOk.error)
  assert.equal(readFileSync(cookie, 'utf8').trim(), 'sessionid=account-84-web-cookie')
  const binding84 = JSON.parse(readFileSync(join(usageRoot, 'doubao-usage-binding.json'), 'utf8'))
  assert.equal(binding84.cliUserId, '84')
  assert.equal(lastQuotaStatus()?.text ?? '', '豆包 8')

  // Per-account vault restore: A (42) and B (84) were both verified and archived.
  // Switching back to A must reuse A's archived cookie (without rewriting the
  // primary doubao-cookie.txt owned by B) and never show B's quota on A.
  passportOwnerId = undefined
  const primaryBeforeSwitch = readFileSync(cookie, 'utf8')
  assert.ok(existsSync(join(usageRoot, 'usage-accounts', '42.json')))
  assert.ok(existsSync(join(usageRoot, 'usage-accounts', '84.json')))
  process.env.FAKE_AUTH_USER_ID = '42'
  overviewUserId = '42'
  const backOnA = await testHooks.buildUsage(true)
  assert.equal(backOnA.ok, true, JSON.stringify(backOnA))
  assert.equal(readFileSync(cookie, 'utf8'), primaryBeforeSwitch, 'vault restore must not overwrite primary cookie file')
  assert.equal(backOnA.quota.remaining, 8, `expected A quota remaining 8, got ${JSON.stringify(backOnA.quota)}`)

  process.env.FAKE_AUTH_USER_ID = '84'
  overviewUserId = '84'
  const backOnB = await testHooks.buildUsage(true)
  assert.equal(backOnB.ok, true, JSON.stringify(backOnB))
  passportOwnerId = undefined

  // Real Doubao overview omits user_id at data root: passport user_id check plus
  // cookie fingerprint binding still authorizes the matching account safely.
  overviewOmitsUserId = true
  process.env.FAKE_AUTH_USER_ID = '42'
  overviewUserId = '42'
  const omitsId = await testHooks.buildUsage(true)
  assert.equal(omitsId.ok, true, JSON.stringify(omitsId))
  overviewOmitsUserId = false
  process.env.FAKE_AUTH_USER_ID = '84'
  overviewUserId = '84'

  console.log('usage identity binding, passport user_id verification, explicit cookie binding, external/profile switch withdrawal, unknown identity, in-flight fencing and no-Python non-default config passed')
} finally {
  try { await worker.deactivate() } catch {}
  rmSync(root, { recursive: true, force: true })
}
