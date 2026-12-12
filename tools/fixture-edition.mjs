// Compile a legacy fixture with the locked renderer and an isolated edition
// loaded from the upstream revision that the port's existing edition store pins.
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { mkdtempSync, readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { pathToFileURL } from 'node:url'

const store = JSON.parse(readFileSync(new URL('../data/legacy_1x/editions.json', import.meta.url)))
const root = process.env.NM_REFERENCE_ROOT
const editions = new Map()

export function editionPin (version) {
  const entry = store.editions[store.lineMap[version] ?? version]
  assert.ok(entry && /^[a-f0-9]{40}$/.test(entry.revision), 'Unbundled shaders edition ' + version)
  return { edition: entry.edition, revision: entry.revision }
}

function extract (revision) {
  const repo = process.env.NM_LEGACY_SOURCE_REPO || root
  const git = (...args) => execFileSync('git', ['-C', repo, ...args], { maxBuffer: 1 << 28 })
  assert.equal(git('rev-parse', revision + '^{commit}').toString().trim(), revision)
  const paths = ['shaders/src', 'shaders/effects', 'share/palettes.json']
  for (const entry of git('ls-tree', '-rz', revision, '--', ...paths).toString().split('\0').filter(Boolean)) {
    assert.match(entry, /^100(?:644|755) blob /)
  }
  const data = git('archive', '--format=tar', revision, '--',
    ':(glob)shaders/src/**/*.js', ':(glob)shaders/effects/**/*.js', ':(glob)shaders/effects/**/*.wgsl',
    ':(glob)shaders/effects/**/*.glsl', ':(glob)shaders/effects/**/*.vert', ':(glob)shaders/effects/**/*.frag',
    'shaders/effects/manifest.json', 'share/palettes.json')
  const dir = mkdtempSync(join(tmpdir(), 'nm-edition-'))
  process.once('exit', () => rmSync(dir, { recursive: true, force: true }))
  execFileSync('tar', ['-xf', '-', '-C', dir], { input: data })
  return join(dir, 'shaders/effects')
}

function getProvider (version) {
  const pin = editionPin(version)
  if (!editions.has(pin.edition)) {
    const dir = extract(pin.revision)
    const manifest = JSON.parse(readFileSync(join(dir, 'manifest.json')))
    const effects = {}
    async function loadEffect (id) {
      assert.ok(Object.hasOwn(manifest, id), 'Missing effect ' + id)
      const { default: definition } = await import(pathToFileURL(join(dir, id, 'definition.js')))
      const instance = typeof definition === 'function' ? new definition() : definition
      const effect = JSON.parse(JSON.stringify(instance))
      effect.shaders = {}
      // Match the edition bundler's insertion order, including split stages.
      for (const [name, type] of Object.entries(manifest[id].glsl ?? {})) {
        const shader = effect.shaders[name] = {}
        const read = suffix => readFileSync(join(dir, id, 'glsl', name + suffix), 'utf8')
        if (type === 'combined') shader.glsl = read('.glsl')
        if (type.v) shader.vertex = read('.vert')
        if (type.f) shader.fragment = read('.frag')
      }
      for (const name of Object.keys(manifest[id].wgsl ?? {})) {
        const shader = effect.shaders[name] ??= {}
        shader.wgsl = readFileSync(join(dir, id, 'wgsl', name + '.wgsl'), 'utf8')
      }
      effects[id] = effect
      return structuredClone(effect)
    }
    editions.set(pin.edition, { manifest, loadEffect, effects })
  }
  return editions.get(pin.edition)
}

export async function compileFixture (ref, source) {
  const { extractShadersPragma, withLegacyEdition } = await import(
    pathToFileURL(join(root, 'shaders/src/runtime/shaders-pragma.js')))
  const version = extractShadersPragma(source)
  if (!version) return { graph: ref.compileGraph(source), renderer: null }
  const provider = getProvider(version)
  const renderer = new ref.CanvasRenderer({ legacyShadersProvider: { [version]: provider } })
  const edition = await renderer._ensureLegacyEditionForDsl(version, source)
  const graph = withLegacyEdition(edition, () => ref.compileGraph(source))
  assert.equal(graph.shaders, version)
  assert.ok(edition.loadedEffects.size > 0, 'Legacy edition loaded no effects')
  const effects = Object.fromEntries([...edition.loadedEffects.keys()].map(id => [id, provider.effects[id]]))
  return { graph, renderer, bundle: { version, manifest: provider.manifest, effects } }
}
