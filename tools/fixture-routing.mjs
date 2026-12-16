// Migrate once at the pinned source. Device checks and the pixel sweep use
// identical programs except for compiler-only witnesses of camera migrations.
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { basename, join, resolve } from 'node:path'
import { pathToFileURL } from 'node:url'
import { compileFixture, editionPin } from './fixture-edition.mjs'
import { bootstrapReference, normalizeGraph } from './reference-oracle.mjs'

const hash = data => createHash('sha256').update(data).digest('hex')
const cameraLine = /^camera\(.*\)$/gm

function statement (camera) {
  const vector = v => '[' + v.join(', ') + ']'
  return 'camera(pos: ' + vector(camera.pos) + ', target: ' + vector(camera.target) +
    ', up: ' + vector(camera.up) + ', fov: ' + (camera.fov ?? 60) + ', height: ' + camera.height + ')'
}

function dumpGraph (source) {
  const dir = mkdtempSync(join(tmpdir(), 'nm-route-'))
  try {
    const input = join(dir, 'program.dsl')
    const out = join(dir, 'result.jsonl')
    writeFileSync(input, source)
    execFileSync(process.env.NM_DSL || resolve('build/nm-dump'), ['dump', 'graph', '--out', out, input])
    return JSON.parse(readFileSync(out, 'utf8'))
  } finally {
    rmSync(dir, { recursive: true, force: true })
  }
}

async function refusal (ref, source, expected) {
  let reference
  try {
    await compileFixture(ref, source)
  } catch (error) {
    reference = error
  }
  assert.equal(reference?.code, 'ERR_COMPILATION_FAILED', source)
  assert.deepEqual(reference.diagnostics.map(d => [d.code, d.severity]), expected)
  const { error } = dumpGraph(source)
  assert.deepEqual(error, JSON.parse(JSON.stringify(reference)), source)
  return { source, error }
}

async function route (ref, id, original) {
  // Bootstrap the reference grammar before importing the migration module.
  const { migrate, MIGRATED_CAMERA, MESH_MIGRATED_CAMERA } =
    await import(pathToFileURL(join(process.env.NM_REFERENCE_ROOT, 'shaders/src/lang/migration.js')))
  const migration = migrate(original)
  const record = { original, originalSha256: hash(original), migration }
  const camera = migration.source.match(cameraLine) ?? []
  let input = migration.source
  const failures = migration.report.filter(r => r.kind === 'failed')
  if (failures.length) {
    assert.match(id, /^classicNoisedeck_cellNoise__texInfluence_(?:add|divide|max|min|mod|multiply|subtract)$/)
    assert.deepEqual(failures.map(r => [r.effect, r.input]), [['classicNoisedeck/cellNoise', 'texInfluence']])
    assert.equal(input, original)
    assert.deepEqual(migration.revision, { from: 0, to: 0 })
    assert.equal(migration.changed, false)
    assert.match(original, /^search classicNoisedeck\n/)
    record.refusals = [await refusal(ref, original, [['S001', 'error'], ['S005', 'error']])]
    input = original.replace('\n', '\nshaders 1\n')
  }
  if (id === 'solid') {
    assert.equal(record.originalSha256, 'c0c53ed6fdd9783489c9fd4817f2c526d74d6d06fa4496d6e3224624da544fef')
    assert.deepEqual(migration.revision, { from: 0, to: 10 })
    const refusals = []
    for (const source of [original, input, original.replace('\n', '\nshaders 1\n')]) {
      refusals.push(await refusal(ref, source, [['S002', 'warning'], ['S009', 'error']]))
    }
    return { ...record, lane: 'matched-refusal', refusals, ...editionPin('1') }
  }
  if (camera.length) {
    assert.equal(camera.length, 1, id)
    assert.doesNotMatch(original, cameraLine)
    // Point renderers migrate their field of view. Mesh zoom migrates to height.
    if (id === 'heightGrid_pointsRender_perspective' || id === 'timed_heightGrid_pointsRender_perspective') {
      assert.equal(camera[0], statement({ ...MIGRATED_CAMERA, fov: 70 }), id)
    } else if (id === 'meshRenderCustom' || id === 'meshRenderParams') {
      const height = id === 'meshRenderCustom' ? 1.25 : 1.538462
      assert.equal(camera[0], statement({ ...MESH_MIGRATED_CAMERA, height }), id)
    } else {
      assert.ok([MIGRATED_CAMERA, MESH_MIGRATED_CAMERA].some(c => statement(c) === camera[0]), id)
    }
    return { ...record, lane: 'excluded-experimental' }
  }
  const version = /^shaders\s+(1(?:\.\d+){0,2})$/m.exec(input)?.[1]
  const lane = version ? 'legacy' : 'stable'
  if (version) Object.assign(record, editionPin(version))
  return { ...record, lane, input, inputSha256: hash(input) }
}

export async function * devicePrograms (ref, dir, extra = []) {
  const programs = readdirSync(dir).filter(f => f.endsWith('.dsl')).sort()
    .map(file => [file, readFileSync(join(dir, file), 'utf8')])
  for (const [index, [file, original]] of [...programs, ...extra].entries()) {
    const record = await route(ref, basename(file, '.dsl'), original)
    if (record.lane === 'matched-refusal') {
      console.error(file + ': matched refusal in both editions')
      continue
    }
    if (record.lane === 'excluded-experimental') {
      const migrated = record.migration.source
      const source = migrated.replace(/^camera\(.*\)\n/m, '')
      assert.doesNotMatch(source, cameraLine)
      const graph = ref.compileGraph(source)
      const { result } = dumpGraph(source)
      assert.deepEqual(result, normalizeGraph(graph), file)
      yield { file: file.replace(/\.dsl$/, '-witness.dsl'), source, graph, index, renderer: null }
    } else {
      yield { file, index, source: record.input, ...await compileFixture(ref, record.input) }
    }
  }
}

if (process.argv[1] && pathToFileURL(process.argv[1]).href === import.meta.url) {
  const ref = await bootstrapReference()
  const records = {}
  for (const [id, path] of Object.entries(JSON.parse(readFileSync(0, 'utf8')))) {
    assert.equal(id, basename(path, '.dsl'))
    records[id] = await route(ref, id, readFileSync(path, 'utf8'))
  }
  writeFileSync(process.argv[2], JSON.stringify(records) + '\n')
}
