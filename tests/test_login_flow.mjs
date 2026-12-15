import assert from 'node:assert/strict'
import { mkdtempSync, readFileSync, rmSync } from 'node:fs'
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
process.env.FAKE_QR_SOURCE = source
process.env.FAKE_QR_PATH = emitted.replaceAll('\\', '/')

const { testHooks } = await import('../src/worker.ts')

async function waitFor(states, timeout = 5000) {
  const deadline = Date.now() + timeout
  while (Date.now() < deadline) {
    const state = testHooks.loginState()
    if (states.includes(state.state)) return state
    await new Promise((resolveWait) => setTimeout(resolveWait, 25))
  }
  throw new Error(`timed out; current state is ${testHooks.loginState().state}`)
}

async function begin(mode) {
  process.env.FAKE_LOGIN_MODE = mode
  rmSync(auth, { force: true })
  await testHooks.startLogin()
  return waitFor(mode === 'wait' ? ['qr'] : ['signed-in', 'expired', 'failed'])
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
  console.log('login QR, success, switch, cancellation, expiry and failure simulations passed')
} finally {
  try { await testHooks.stopLogin('cancelled', 'test cleanup') } catch {}
  testHooks.clearLoginQr()
  rmSync(root, { recursive: true, force: true })
}
