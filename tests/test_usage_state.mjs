import assert from 'node:assert/strict'
import { linkSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join, resolve } from 'node:path'

const fake = process.argv[2]
assert.ok(fake, 'fake CLI path is required')
const root = mkdtempSync(join(tmpdir(), 'doubao-usage-test-'))
const auth = join(root, 'auth-state')
const usageRoot = process.platform === 'win32' ? join(root, 'doubao-acp') : join(root, '.doubao-acp')
const cookie = join(usageRoot, 'doubao-cookie.txt')

process.env.DOUBAO_ACP_CLI_EXE = resolve(fake)
process.env.FAKE_AUTH_FILE = auth
process.env.FAKE_AUTH_USER_ID = '42'
process.env.LOCALAPPDATA = root
process.env.HOME = root
mkdirSync(dirname(cookie), { recursive: true })
writeFileSync(auth, 'signed-in')
writeFileSync(cookie, 'sessionid=plugin-owned-test-authorization')

let holdOverview = false
let releaseOverview = null
let overviewStarted = null
let markOverviewStarted = null
let overviewUserId = '84'

function json(data) {
  return new Response(JSON.stringify({ code: 0, data }), {
    status: 200,
    headers: { 'content-type': 'application/json' }
  })
}

globalThis.fetch = async (url) => {
  if (String(url).includes('/subscription/overview/')) {
    markOverviewStarted?.()
    if (holdOverview) await new Promise((resolveWait) => { releaseOverview = resolveWait })
    return json({
      user_id: overviewUserId,
      current_subscription: { display: { short_name: 'Test' } },
      quota_balance_overview: {
        total_remaining_amount: '8',
        top_items: [{ display_name: 'Test', total_amount: '10', used_amount: '2', used_percent: 20 }],
        summaries: [{ category: 1, remaining_amount: '8', title: 'Test' }]
      }
    })
  }
  if (String(url).includes('/usage/timeline/')) return json({ entries: [], has_more: false })
  throw new Error(`unexpected fetch: ${url}`)
}

const { testHooks } = await import('../src/worker.ts')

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
  const rotatedAuthorization = await testHooks.buildUsage(true)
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

  console.log('usage identity binding, renewal limit, same-account recovery and concurrent switch simulations passed')
} finally {
  rmSync(root, { recursive: true, force: true })
}
