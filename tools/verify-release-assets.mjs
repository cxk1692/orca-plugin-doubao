import assert from 'node:assert/strict'
import { createHash } from 'node:crypto'
import { existsSync, readFileSync } from 'node:fs'
import { basename, join, resolve } from 'node:path'

const metadataPath = resolve(process.argv[2] ?? '')
assert.ok(process.argv[2] && existsSync(metadataPath), 'release metadata path is required')
const dist = process.argv[3] ? resolve(process.argv[3]) : null
const metadata = JSON.parse(readFileSync(metadataPath, 'utf8'))
const manifest = JSON.parse(readFileSync(new URL('../orca-plugin.json', import.meta.url), 'utf8'))
const worker = readFileSync(new URL('../src/worker.ts', import.meta.url), 'utf8')

assert.match(metadata.tag, /^v\d+\.\d+\.\d+$/)
assert.equal(metadata.tag, `v${manifest.version}`, 'metadata tag must match the manifest version')
assert.ok(Number.isSafeInteger(metadata.runId) && metadata.runId > 0, 'runId must be a positive integer')
assert.match(metadata.sourceCommit, /^[0-9a-f]{40}$/)
assert.equal(metadata.assets.length, 2, 'exactly two native assets are required')

const expectedFiles = new Set(['doubao-acp-shim.exe', 'doubao-acp-shim'])
for (const asset of metadata.assets) {
  assert.ok(expectedFiles.delete(asset.file), `unexpected or duplicate asset: ${asset.file}`)
  assert.match(asset.sha256, /^[0-9a-f]{64}$/)
  assert.ok(asset.artifact.startsWith('doubao-acp-shim-'), `unexpected artifact name: ${asset.artifact}`)
  const url = `https://github.com/maolouis/orca-plugin-doubao/releases/download/${metadata.tag}/${asset.file}`
  assert.ok(worker.includes(`url: '${url}'`), `worker does not pin ${url}`)
  assert.ok(worker.includes(`sha256: '${asset.sha256}'`), `worker does not pin ${asset.file} SHA-256`)

  if (dist) {
    const file = join(dist, asset.file)
    const checksumFile = `${file}.sha256`
    assert.ok(existsSync(file), `missing release asset: ${file}`)
    assert.ok(existsSync(checksumFile), `missing checksum file: ${checksumFile}`)
    const actual = createHash('sha256').update(readFileSync(file)).digest('hex')
    assert.equal(actual, asset.sha256, `${asset.file} bytes do not match pinned SHA-256`)
    const fields = readFileSync(checksumFile, 'utf8').trim().split(/\s+/)
    assert.deepEqual(fields, [asset.sha256, basename(file)], `${asset.file}.sha256 is not canonical`)
  }
}
assert.equal(expectedFiles.size, 0, `missing asset metadata: ${[...expectedFiles].join(', ')}`)

console.log(`verified ${metadata.tag} release metadata${dist ? ' and exact asset bytes' : ''}`)
