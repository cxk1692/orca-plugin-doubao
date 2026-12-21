import assert from 'node:assert/strict'
import { existsSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import process from 'node:process'
import QRCode from 'qrcode'

if (process.platform !== 'win32') {
  console.log('multi-account profile isolation is Windows-only; skipped on this platform')
  process.exit(0)
}

const fake = process.argv[2]
assert.ok(fake, 'fake CLI path is required')
const root = mkdtempSync(join(tmpdir(), 'doubao-account-test-'))
const source = join(root, 'official-qr.png')
const emitted = join(root, 'emitted-qr.png')
const marker = join(root, 'doubao-acp', 'bin', 'doubao-acp-active-account.txt')
const accountsRoot = join(root, 'doubao-acp', 'accounts')
const systemAuthFile = join(root, 'doubao_cli', 'fake-auth')
const acct1Root = join(accountsRoot, 'profiles', 'acct-1')
const acct1AuthFile = join(acct1Root, 'doubao_cli', 'fake-auth')
await QRCode.toFile(source, 'doubao-account-test', { errorCorrectionLevel: 'M' })

process.env.LOCALAPPDATA = root
process.env.DOUBAO_ACP_CLI_EXE = resolve(fake)
process.env.FAKE_PROFILE_AUTH = '1'
process.env.FAKE_QR_SOURCE = source
process.env.FAKE_QR_PATH = emitted.replaceAll('\\', '/')
process.env.FAKE_AUTH_USER_ID = '42'
process.env.FAKE_LOGIN_MODE = 'success'
delete process.env.FAKE_AUTH_FILE

const { testHooks } = await import('../src/worker.ts')
const stagingDirs = () => readdirSync(accountsRoot).filter((name) => name.startsWith('staging-'))
const markerText = () => readFileSync(marker, 'utf8').trim()

async function waitFor(states, timeout = 8000) {
  const deadline = Date.now() + timeout
  while (Date.now() < deadline) {
    const state = testHooks.loginState()
    if (states.includes(state.state)) return state
    await new Promise((resolveWait) => setTimeout(resolveWait, 25))
  }
  throw new Error(`timed out; current state is ${testHooks.loginState().state}`)
}

async function loginAs(userId, addAccount) {
  process.env.FAKE_AUTH_USER_ID = userId
  if (addAccount) await testHooks.startAddAccountLogin()
  else await testHooks.startLogin()
  const done = await waitFor(['signed-in', 'failed', 'expired'])
  assert.equal(done.state, 'signed-in', JSON.stringify(done))
  return done
}

try {
  const first = await loginAs('42', false)
  assert.match(first.message, /用户 42/)
  assert.equal(existsSync(systemAuthFile), true)
  let store = testHooks.accountsStore()
  assert.equal(store.activeId, 'system')
  assert.equal(store.profiles[0].userId, '42')

  process.env.FAKE_AUTH_USER_ID = '43'
  await testHooks.startAddAccountLogin()
  const midAdd = await testHooks.readAuth(false, testHooks.activeCliEnv())
  assert.equal(midAdd.userId, '42', 'adding an account must not log out the current account')
  const added = await waitFor(['signed-in', 'failed', 'expired'])
  assert.equal(added.state, 'signed-in', JSON.stringify(added))
  store = testHooks.accountsStore()
  assert.equal(store.activeId, 'acct-1')
  assert.equal(store.profiles.length, 2)
  assert.equal(store.profiles.find((p) => p.id === 'system')?.userId, '42')
  assert.equal(store.profiles.find((p) => p.id === 'acct-1')?.userId, '43')
  assert.equal(stagingDirs().length, 0)
  assert.equal(markerText(), acct1Root)
  assert.equal(readFileSync(systemAuthFile, 'utf8'), '42')
  assert.equal(readFileSync(acct1AuthFile, 'utf8'), '43')

  const acct1Mtime = statSync(acct1AuthFile).mtimeMs
  const qrMtime = statSync(emitted).mtimeMs
  assert.equal((await testHooks.activateAccount('system', false)).ok, false)
  assert.equal((await testHooks.activateAccount('system', true)).ok, true)
  assert.equal(testHooks.accountsStore().activeId, 'system')
  assert.equal(markerText(), '')
  assert.equal((await testHooks.readAuth(true)).userId, '42')
  assert.equal(readFileSync(acct1AuthFile, 'utf8'), '43')
  assert.equal(statSync(acct1AuthFile).mtimeMs, acct1Mtime)
  assert.equal(statSync(emitted).mtimeMs, qrMtime, 'fast switch must not trigger login QR')

  const back = await testHooks.activateAccount('acct-1', true)
  assert.equal(back.ok, true, JSON.stringify(back))
  assert.equal((await testHooks.readAuth(true)).userId, '43')
  assert.equal((await testHooks.readAuth(true, testHooks.cliEnvForRoot(null))).userId, '42')
  assert.equal((await testHooks.activateAccount('acct-1', true)).ok, true)
  assert.equal((await testHooks.activateAccount('acct-404', true)).ok, false)

  assert.equal((await testHooks.activateAccount('system', true)).ok, true)
  rmSync(acct1AuthFile, { force: true })
  const failedSwitch = await testHooks.activateAccount('acct-1', true)
  assert.equal(failedSwitch.ok, false)
  assert.equal(testHooks.accountsStore().activeId, 'system')
  assert.equal(markerText(), '')
  assert.equal((await testHooks.readAuth(true)).userId, '42')

  await loginAs('42', true)
  store = testHooks.accountsStore()
  assert.equal(store.profiles.length, 2)
  assert.equal(store.activeId, 'system')

  await loginAs('43', true)
  store = testHooks.accountsStore()
  assert.equal(store.profiles.length, 2)
  assert.equal(store.activeId, 'acct-1')
  assert.equal(readFileSync(acct1AuthFile, 'utf8'), '43')

  process.env.FAKE_LOGIN_MODE = 'wait'
  process.env.FAKE_AUTH_USER_ID = '44'
  await testHooks.startAddAccountLogin()
  await waitFor(['qr'])
  assert.equal(stagingDirs().length, 1)
  await testHooks.stopLogin('cancelled', 'test cancel add')
  process.env.FAKE_LOGIN_MODE = 'success'
  assert.equal(stagingDirs().length, 0)
  assert.equal(testHooks.accountsStore().activeId, 'acct-1')
  assert.equal((await testHooks.readAuth(true)).userId, '43')

  console.log('multi-account profiles, no-rescan switch, rollback and staging cleanup passed')
} finally {
  try { await testHooks.stopLogin('cancelled', 'test cleanup') } catch {}
  testHooks.clearLoginQr()
  rmSync(root, { recursive: true, force: true })
}
