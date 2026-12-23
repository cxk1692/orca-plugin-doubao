import assert from 'node:assert/strict'
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { DatabaseSync } from 'node:sqlite'

const root = mkdtempSync(join(tmpdir(), 'doubao-bridge-target-test-'))
process.env.LOCALAPPDATA = root
process.env.HOME = root
process.env.APPDATA = join(root, 'roaming')
mkdirSync(join(process.env.APPDATA, 'orca', 'profiles', 'local-default'), { recursive: true })

const { testHooks } = await import('../src/worker.ts')
const shimDir = join(root, 'shim-bin')
mkdirSync(shimDir, { recursive: true })
const shimPath = join(shimDir, process.platform === 'win32' ? 'doubao-acp-shim.exe' : 'doubao-acp-shim')
writeFileSync(shimPath, 'placeholder', 'utf8')
writeFileSync(
  join(shimDir, 'doubao-acp-account-models.json'),
  JSON.stringify({
    schemaVersion: 1,
    userId: '42',
    fingerprint: 'fp-1',
    selectedModelId: '5101',
    selectedModelName: 'DeepSeek V4.1 Flash',
    models: [
      { id: '5101', name: 'DeepSeek V4.1 Flash' },
      { id: '12295726850', name: 'Kimi K3.2 Flash' }
    ]
  }),
  'utf8'
)
const lastModelPath = join(shimDir, 'doubao-acp-last-model.txt')
const realDbPath = join(process.env.APPDATA, 'orca', 'profiles', 'local-default', 'profile-state.db')

function writeSettings(overrides) {
  const db = new DatabaseSync(realDbPath)
  try {
    db.exec('CREATE TABLE IF NOT EXISTS profile_state_documents (domain TEXT PRIMARY KEY, payload TEXT NOT NULL)')
    db.prepare('DELETE FROM profile_state_documents WHERE domain = ?').run('settings')
    db.prepare('INSERT INTO profile_state_documents (domain, payload) VALUES (?, ?)').run('settings', JSON.stringify(overrides))
  } finally {
    db.close()
  }
}

try {
  // 1. Explicit last model ID wins over snapshot selectedModelId, reported via targetModelId/Name only.
  writeFileSync(lastModelPath, '12295726850\tKimi K3.2 Flash\n', 'utf8')
  writeSettings({ agentCmdOverrides: { kimi: shimPath, copilot: 'original-copilot-binary' } })
  const active = await testHooks.readBridgeForTest(shimPath, realDbPath)
  assert.equal(active.targetModelId, '12295726850')
  assert.equal(active.targetModelName, 'Kimi K3.2 Flash')
  assert.equal('modelSlot' in active, false, 'bridge state must not expose a copilot model slot')
  assert.equal('copilotOverride' in active, false, 'bridge state must not read/drive copilotOverride')

  // 2. Without last-model preference, fall back to snapshot selected model ID.
  rmSync(lastModelPath, { force: true })
  const fallback = await testHooks.readBridgeForTest(shimPath, realDbPath)
  assert.equal(fallback.targetModelId, '5101')
  assert.equal(fallback.targetModelName, 'DeepSeek V4.1 Flash')

  // 3. Plugin never rewrites agentCmdOverrides.copilot: settings DB payload stays byte-identical.
  writeSettings({ agentCmdOverrides: { kimi: shimPath, copilot: 'original-copilot-binary' } })
  const before = new DatabaseSync(realDbPath, { readOnly: true })
  const payloadBefore = before.prepare('SELECT payload FROM profile_state_documents WHERE domain = ?').get('settings').payload
  before.close()
  await testHooks.readBridgeForTest(shimPath, realDbPath)
  await testHooks.runtimeHealth()
  const after = new DatabaseSync(realDbPath, { readOnly: true })
  const payloadAfter = after.prepare('SELECT payload FROM profile_state_documents WHERE domain = ?').get('settings').payload
  after.close()
  assert.equal(payloadAfter, payloadBefore, 'plugin must never modify agentCmdOverrides (including copilot)')
  assert.ok(payloadAfter.includes('original-copilot-binary'))
  assert.ok(readFileSync(shimPath, 'utf8') === 'placeholder', 'shim path not overwritten')

  console.log('test_bridge_model_target.mjs: OK')
} finally {
  rmSync(root, { recursive: true, force: true })
}
