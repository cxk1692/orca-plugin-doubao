import assert from 'node:assert/strict'
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import process from 'node:process'
import jsQR from 'jsqr'
import { PNG } from 'pngjs'
import QRCode from 'qrcode'

const fake = process.argv[2]
assert.ok(fake, 'fake CLI path is required')
const root = mkdtempSync(join(tmpdir(), 'doubao-login-test-'))
const source = join(root, 'official-qr.png')
const emitted = join(root, 'emitted-qr.png')
const auth = join(root, 'auth-state')
await QRCode.toFile(source, 'doubao-login-test', { errorCorrectionLevel: 'M' })

process.env.DOUBAO_ACP_CLI_EXE = resolve(fake)
process.env.FAKE_AUTH_FILE = auth
process.env.LOCALAPPDATA = root
process.env.HOME = root
process.env.APPDATA = join(root, 'roaming')
process.env.FAKE_QR_SOURCE = source
process.env.FAKE_QR_PATH = emitted.replaceAll('\\', '/')
process.env.DOUBAO_ACP_LOGIN_RETRY_MS = '60'
process.env.DOUBAO_ACP_LOGIN_QR_TIMEOUT_MS = '3000'
process.env.DOUBAO_ACP_LOGIN_SCAN_MS = '6000'
process.env.DOUBAO_ACP_LOGIN_BUDGET_MS = '15000'
process.env.DOUBAO_ACP_AUTH_TIMEOUT_MS = '5000'

const { testHooks } = await import('../src/worker.ts')

async function waitFor(states, timeout = 5000) {
  const deadline = Date.now() + timeout
  while (Date.now() < deadline) {
    const state = testHooks.loginState()
    if (states.includes(state.state)) return state
    await new Promise((resolveWait) => setTimeout(resolveWait, 25))
  }
  throw new Error(`timed out; current state is ${testHooks.loginState().state}: ${testHooks.loginState().message}`)
}

async function begin(mode) {
  process.env.FAKE_LOGIN_MODE = mode
  rmSync(auth, { force: true })
  await testHooks.startLogin()
  return waitFor(mode === 'wait' ? ['qr'] : ['signed-in', 'expired', 'failed'], 12000)
}

try {
  const parsed = testHooks.qrPathFromOutput(`QR code: ${process.env.FAKE_QR_PATH}`)
  assert.equal(parsed, process.env.FAKE_QR_PATH)
  const published = testHooks.publishQr(source)
  const publishedFile = resolve(published)
  const publishedPng = PNG.sync.read(readFileSync(publishedFile))
  const publishedDecoded = jsQR(new Uint8ClampedArray(publishedPng.data), publishedPng.width, publishedPng.height)
  assert.equal(publishedDecoded?.data, 'doubao-login-test', 'panel QR must decode to official CLI payload')
  testHooks.clearLoginQr()

  process.env.FAKE_LOGIN_MODE = 'success'
  rmSync(auth, { force: true })
  await testHooks.startLogin()
  await waitFor(['qr', 'signed-in'])
  const signedIn = await waitFor(['signed-in'])
  assert.equal(signedIn.state, 'signed-in')
  const authState = await testHooks.readAuth(true)
  assert.equal(authState.userId, '42', JSON.stringify(authState))

  await testHooks.switchAccount()
  await waitFor(['signed-in'])

  await begin('wait')
  const cancelled = await testHooks.stopLogin('cancelled', 'test cancellation')
  assert.equal(cancelled.state, 'cancelled')

  const expired = await begin('expired')
  assert.equal(expired.state, 'expired')

  const failed = await begin('fail')
  assert.equal(failed.state, 'failed')

  // QR_IMAGE= prefix + ANSI wrapper is recognized.
  const ansiQr = `\x1b[32mQR_IMAGE=${process.env.FAKE_QR_PATH}\x1b[0m`
  assert.equal(testHooks.qrPathFromOutput(ansiQr), process.env.FAKE_QR_PATH)

  // Regression: CLI prints QR_IMAGE= before the PNG exists on disk; worker must
  // wait for the file instead of killing the login child on first ENOENT, and
  // must publish under a brand-new file name every time (Issue #17 caching).
  process.env.FAKE_QR_FORMAT = 'qr_image'
  process.env.FAKE_QR_WRITE_DELAY_MS = '600'
  process.env.FAKE_LOGIN_MODE = 'success'
  rmSync(auth, { force: true })
  const starting = await testHooks.startLogin()
  assert.equal(starting.state, 'starting')
  const delayedQr = await waitFor(['qr'], 6000)
  assert.ok(delayedQr.qrAsset && existsSync(resolve(delayedQr.qrAsset)))
  const delayedDecoded = jsQR(
    new Uint8ClampedArray(PNG.sync.read(readFileSync(resolve(delayedQr.qrAsset))).data),
    PNG.sync.read(readFileSync(resolve(delayedQr.qrAsset))).width,
    PNG.sync.read(readFileSync(resolve(delayedQr.qrAsset))).height
  )
  assert.equal(delayedDecoded?.data, 'doubao-login-test')
  const signedAfterDelay = await waitFor(['signed-in'], 6000)
  assert.equal(signedAfterDelay.state, 'signed-in')
  delete process.env.FAKE_QR_FORMAT
  delete process.env.FAKE_QR_WRITE_DELAY_MS

  // Regression: transient conflict / exit 7 before a QR is printed is retried
  // automatically in the background instead of surfacing an immediate failure.
  const transientCounter = join(root, 'transient-counter.txt')
  rmSync(transientCounter, { force: true })
  process.env.FAKE_LOGIN_TRANSIENT_FILE = transientCounter
  process.env.FAKE_LOGIN_TRANSIENT_COUNT = '2'
  process.env.FAKE_LOGIN_MODE = 'success'
  rmSync(auth, { force: true })
  await testHooks.startLogin()
  const retriedSigned = await waitFor(['signed-in'], 8000)
  assert.equal(retriedSigned.state, 'signed-in')
  delete process.env.FAKE_LOGIN_TRANSIENT_FILE
  delete process.env.FAKE_LOGIN_TRANSIENT_COUNT

  // Regression: stale auth status still says 'ok' for several probes right
  // after logout. switchAccount / startLogin must NOT short-circuit to
  // 'signed-in' and must actually spawn official login and show a fresh QR.
  const staleCounter = join(root, 'auth-stale-counter.txt')
  rmSync(staleCounter, { force: true })
  writeFileSync(auth, 'signed-in')
  process.env.FAKE_AUTH_STALE_COUNTER = staleCounter
  process.env.FAKE_AUTH_STALE_COUNT = '8'
  process.env.FAKE_LOGIN_MODE = 'wait'
  const switchStart = await testHooks.switchAccount()
  assert.equal(switchStart.state, 'starting')
  const switchQr = await waitFor(['qr'], 8000)
  assert.equal(switchQr.state, 'qr')
  assert.notEqual(switchQr.qrAsset, delayedQr.qrAsset, 'each QR must use a unique asset path')
  await testHooks.stopLogin('cancelled', 'stale-ok regression done')
  delete process.env.FAKE_AUTH_STALE_COUNTER
  delete process.env.FAKE_AUTH_STALE_COUNT
  rmSync(staleCounter, { force: true })

  // Regression: cancelling during retry backoff must stay 'cancelled' and not
  // spawn another attempt or overwrite state later.
  const longCounter = join(root, 'long-transient-counter.txt')
  rmSync(longCounter, { force: true })
  process.env.FAKE_LOGIN_TRANSIENT_FILE = longCounter
  process.env.FAKE_LOGIN_TRANSIENT_COUNT = '50'
  process.env.DOUBAO_ACP_LOGIN_RETRY_MS = '400'
  rmSync(auth, { force: true })
  await testHooks.startLogin()
  await new Promise((resolveWait) => setTimeout(resolveWait, 120))
  const cancelledInBackoff = await testHooks.stopLogin('cancelled', 'user cancelled during retry')
  assert.equal(cancelledInBackoff.state, 'cancelled')
  await new Promise((resolveWait) => setTimeout(resolveWait, 900))
  assert.equal(testHooks.loginState().state, 'cancelled', 'login must not resurrect after cancellation')
  delete process.env.FAKE_LOGIN_TRANSIENT_FILE
  delete process.env.FAKE_LOGIN_TRANSIENT_COUNT
  process.env.DOUBAO_ACP_LOGIN_RETRY_MS = '60'

  // Real Doubao CLI 2.38.x `auth status` wording classification:
  // re-verification / lock / service warm-up -> 'unknown' (never clear identity);
  // confirmed logged-out / credential invalid -> 'failed' (clear identity),
  // even when mixed with transient words.
  const authOutCases = [
    ['当前无法确认登录状态', 'unknown'],
    ['当前会话无法在线复核，请稍后重试', 'unknown'],
    ['在线复核的会话已结束', 'unknown'],
    ['登录会话正被其他 CLI 进程使用，请等待该进程退出', 'unknown'],
    ['设备注册服务暂时不可用', 'unknown'],
    ['暂时无法确认登录状态', 'unknown'],
    ['当前未登录', 'failed'],
    ['已在本机退出登录', 'failed'],
    ['已退出登录', 'failed'],
    ['登录凭据或账号身份已失效', 'failed'],
    ['未找到通过验证的账号会话', 'failed'],
    ['登录凭据或账号身份已失效，当前无法确认登录状态', 'failed']
  ]
  const authOutFile = join(root, 'fake-auth-stdout.txt')
  process.env.FAKE_AUTH_STDOUT_FILE = authOutFile
  for (const [text, expectedState] of authOutCases) {
    writeFileSync(authOutFile, text, 'utf8')
    const a = await testHooks.readAuth(false)
    assert.equal(a.state, expectedState, `unexpected auth classification for "${text}": ${JSON.stringify(a)}`)
    assert.equal(a.userId, null, 'non-ok auth must never expose a userId')
  }
  delete process.env.FAKE_AUTH_STDOUT_FILE

  // Regression: already logged out -> switchAccount must NOT spawn redundant
  // `doubao logout`, and real session-lock exit code 1 (not 7) must auto-retry
  // until QR appears.
  const lockCounter = join(root, 'real-lock-counter.txt')
  const logoutCounter = join(root, 'logout-count.txt')
  rmSync(lockCounter, { force: true })
  rmSync(logoutCounter, { force: true })
  rmSync(auth, { force: true })
  process.env.FAKE_LOGOUT_COUNT_FILE = logoutCounter
  process.env.FAKE_LOGIN_SCENARIO = 'real_lock'
  process.env.FAKE_LOGIN_SCENARIO_FILE = lockCounter
  process.env.FAKE_LOGIN_SCENARIO_COUNT = '3'
  process.env.FAKE_LOGIN_MODE = 'wait'
  await testHooks.switchAccount()
  const lockQr = await waitFor(['qr'], 20000)
  assert.equal(lockQr.state, 'qr')
  assert.ok(lockQr.qrAsset && existsSync(resolve(lockQr.qrAsset)))
  assert.equal(existsSync(logoutCounter), false, 'redundant doubao logout must not run when already logged out')
  assert.ok(Number(readFileSync(lockCounter, 'utf8').trim()) >= 4, 'real-lock exit 1 attempts must have been retried')
  await testHooks.stopLogin('cancelled', 'real_lock regression done')
  delete process.env.FAKE_LOGOUT_COUNT_FILE
  delete process.env.FAKE_LOGIN_SCENARIO
  delete process.env.FAKE_LOGIN_SCENARIO_FILE
  delete process.env.FAKE_LOGIN_SCENARIO_COUNT

  // Regression: a QR that expires on the CLI side while displayed must be
  // replaced automatically with a NEW qrAsset filename, never stuck on
  // expired/failed, and never require a manual click.
  const expireCounter = join(root, 'qr-expire-counter.txt')
  rmSync(expireCounter, { force: true })
  rmSync(auth, { force: true })
  process.env.FAKE_LOGIN_SCENARIO = 'qr_expire_once'
  process.env.FAKE_LOGIN_SCENARIO_FILE = expireCounter
  process.env.FAKE_LOGIN_MODE = 'wait'
  await testHooks.startLogin()
  const firstQrState = await waitFor(['qr'], 8000)
  const firstAsset = firstQrState.qrAsset
  assert.ok(firstAsset)
  const refreshDeadline = Date.now() + 15000
  let refreshedQr = testHooks.loginState()
  while (!(refreshedQr.state === 'qr' && refreshedQr.qrAsset && refreshedQr.qrAsset !== firstAsset) && Date.now() < refreshDeadline) {
    await new Promise((r) => setTimeout(r, 50))
    refreshedQr = testHooks.loginState()
  }
  assert.equal(refreshedQr.state, 'qr', `expected refreshed qr state, got ${refreshedQr.state}: ${refreshedQr.message}`)
  assert.notEqual(refreshedQr.qrAsset, firstAsset, 'auto-refreshed QR must publish a brand-new asset filename')
  assert.ok(existsSync(resolve(refreshedQr.qrAsset)), 'refreshed QR asset exists on disk')
  assert.ok(!existsSync(resolve(firstAsset)), 'previous QR asset removed so panel cache cannot serve stale image')
  await testHooks.stopLogin('cancelled', 'qr_expire_once regression done')
  delete process.env.FAKE_LOGIN_SCENARIO
  delete process.env.FAKE_LOGIN_SCENARIO_FILE

  console.log('login QR format/IO retry, unique assets, transient retry, stale-ok switch, backoff cancel, real-string classification, real-lock retry, skip redundant logout, auto QR expiry refresh, and failure simulations passed')
} finally {
  try { await testHooks.stopLogin('cancelled', 'test cleanup') } catch {}
  testHooks.clearLoginQr()
  rmSync(root, { recursive: true, force: true })
}
