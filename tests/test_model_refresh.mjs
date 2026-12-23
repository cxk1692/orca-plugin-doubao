import assert from 'node:assert/strict'
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'

const fake = process.argv[2]
assert.ok(fake, 'fake CLI path is required')
const root = mkdtempSync(join(tmpdir(), 'doubao-model-test-'))
const auth = join(root, 'cli-auth', 'auth-state')

process.env.DOUBAO_ACP_CLI_EXE = resolve(fake)
process.env.FAKE_AUTH_FILE = auth
process.env.FAKE_AUTH_USER_ID = '42'
process.env.LOCALAPPDATA = root
process.env.HOME = root
process.env.APPDATA = join(root, 'roaming')
mkdirSync(join(root, 'cli-auth'), { recursive: true })
writeFileSync(auth, 'signed-in')

const worker = await import('../src/worker.ts')
const { testHooks } = worker
const shimDir = process.platform === 'win32' ? join(root, 'doubao-acp', 'bin') : join(root, '.doubao-acp', 'bin')
const snapshot = join(shimDir, 'doubao-acp-account-models.json')
const lastModel = join(shimDir, 'doubao-acp-last-model.txt')
const modelFile = join(root, 'models.json')

function envelope(models) {
  return JSON.stringify({
    type: 'result',
    subtype: 'success',
    is_error: false,
    result: { type: 'model_list', models }
  }) + '\n'
}

function setAccount(userId, models) {
  process.env.FAKE_AUTH_USER_ID = userId
  writeFileSync(modelFile, envelope(models), 'utf8')
  process.env.FAKE_MODEL_FILE = modelFile
}

const modelsA = [
  { id: 'a-auto', name: 'Auto', is_default: false, efforts: ['low'] },
  { id: 'a-deepseek', name: 'DeepSeek V4.1 Flash', is_default: true, efforts: ['low'] }
]
const modelsB = [
  { id: 'b-auto', name: 'Auto', is_default: false, efforts: ['low'] },
  { id: 'b-deepseek', name: 'DeepSeek V4.1 Flash', is_default: true, efforts: ['low'] }
]
// For B, make DeepSeek the default so the A->B selection below can only pick
// Auto by display name (the same model has a different ID on each account).
modelsB[0].is_default = false
modelsB[1].is_default = true

try {
  // The real CLI wraps the catalog in a result envelope; noise before the JSON
  // line must not break parsing, while an explicit CLI failure is rejected.
  const noisy = `[cli-chat] {"level":"info","eventName":"cli_task_started"}\n${envelope([{ id: 'x-auto', name: 'Auto', is_default: true }])}`
  const parsed = testHooks.parseAccountModels(noisy)
  assert.equal(parsed.models.length, 1)
  assert.equal(parsed.models[0].id, 'x-auto')
  assert.equal(parsed.models[0].isDefault, true)
  assert.throws(() => testHooks.parseAccountModels('{"type":"result","subtype":"error_during_execution","is_error":true,"result":{}}'))

  // First refresh with no saved preference picks the account's default model.
  rmSync(snapshot, { force: true })
  rmSync(lastModel, { force: true })
  setAccount('42', modelsA)
  const first = await testHooks.refreshAccountModelsForTest('42')
  assert.equal(first.userId, '42')
  assert.equal(first.selectedModelId, 'a-deepseek')
  assert.equal(first.selectedModelName, 'DeepSeek V4.1 Flash')

  // A: user selects Auto. Switch to B: B has the same display name under a
  // different ID and a different default; the snapshot must pick b-auto.
  mkdirSync(shimDir, { recursive: true })
  writeFileSync(lastModel, 'a-auto\tAuto\n', 'utf8')
  setAccount('84', modelsB)
  const onB = await testHooks.refreshAccountModelsForTest('84')
  assert.equal(onB.userId, '84')
  assert.equal(onB.selectedModelId, 'b-auto')
  assert.equal(onB.selectedModelName, 'Auto')
  assert.deepEqual(onB.models.map((item) => item.id), ['b-auto', 'b-deepseek'])

  // B: user selects DeepSeek, then switches back to A. A's ID for DeepSeek
  // must be selected automatically (no manual model-ID switch).
  writeFileSync(lastModel, 'b-deepseek\tDeepSeek V4.1 Flash\n', 'utf8')
  setAccount('42', modelsA)
  const backOnA = await testHooks.refreshAccountModelsForTest('42')
  assert.equal(backOnA.userId, '42')
  assert.equal(backOnA.selectedModelId, 'a-deepseek')
  assert.equal(backOnA.selectedModelName, 'DeepSeek V4.1 Flash')
  const persisted = JSON.parse(readFileSync(snapshot, 'utf8'))
  assert.equal(persisted.userId, '42')
  assert.equal(persisted.selectedModelId, 'a-deepseek')
  assert.equal(persisted.acpModels.currentModelId, 'a-deepseek')

  // An identity mismatch discards the snapshot instead of writing another
  // account's catalog under this user.
  const mismatch = await testHooks.refreshAccountModelsForTest('999')
  assert.equal(mismatch, null)
  assert.equal(existsSync(snapshot), false)

  // CLI failure clears any previous snapshot; the shim then falls back to the
  // CLI default and never reuses the old account's model ID.
  setAccount('42', modelsA)
  assert.equal((await testHooks.refreshAccountModelsForTest('42')).selectedModelId, 'a-deepseek')
  process.env.FAKE_MODEL_FAIL = '1'
  const failed = await testHooks.refreshAccountModelsForTest('42')
  assert.equal(failed, null)
  assert.equal(existsSync(snapshot), false)
  delete process.env.FAKE_MODEL_FAIL

  // A delayed response from the previous account must not overwrite the
  // snapshot produced by the newer refresh.
  setAccount('42', modelsA)
  process.env.FAKE_MODEL_DELAY_MS = '1500'
  const delayed = testHooks.refreshAccountModelsForTest('42')
  await new Promise((resolveWait) => setTimeout(resolveWait, 200))
  delete process.env.FAKE_MODEL_DELAY_MS
  setAccount('84', modelsB)
  const newer = await testHooks.refreshAccountModelsForTest('84')
  assert.equal(newer.userId, '84')
  assert.equal(newer.selectedModelId, 'b-deepseek')
  assert.equal(await delayed, null)
  const finalState = await testHooks.readAccountModelState()
  assert.equal(finalState.userId, '84')
  assert.equal(finalState.selectedModelId, 'b-deepseek')

  console.log('model catalog envelope parsing, A->B->A name remapping, failure clearing and stale response fencing passed')
} finally {
  rmSync(root, { recursive: true, force: true })
}