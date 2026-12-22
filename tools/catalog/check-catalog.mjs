#!/usr/bin/env node
import { existsSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, relative, resolve, dirname } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { execFileSync } from 'node:child_process'

const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..')
const out = resolve(process.argv[2] || join(root, 'build/catalog'))
const reference = execFileSync(join(root, 'scripts/reference'), { encoding: 'utf8' }).trim()
// Check 2 compares each catalog definition, projected from the published bundles, field for
// field with the same projection run on the reference's own definition.js files at the pin.
const projected = mkdtempSync(join(tmpdir(), 'nm-catalog-definitions-'))
process.on('exit', () => rmSync(projected, { recursive: true, force: true }))
try {
  execFileSync(process.execPath, [join(root, 'tools/catalog/convert-definitions.mjs')], {
    env: { ...process.env, NM_REFERENCE_ROOT: reference, NM_OUT_DIR: projected },
    stdio: ['ignore', 'ignore', 'pipe']
  })
} catch (error) {
  process.stderr.write(error.stderr ?? '')
  throw error
}
const errors = []
let definitions = 0

// The effects the reference declares at the pin: every <namespace>/<name>/definition.js,
// found independently of the converter's own enumeration and the catalog builder's.
function referenceEffects () {
  const effectsRoot = join(reference, 'shaders/effects')
  const live = new Set()
  for (const ns of readdirSync(effectsRoot, { withFileTypes: true })) {
    if (!ns.isDirectory()) continue
    for (const effect of readdirSync(join(effectsRoot, ns.name), { withFileTypes: true })) {
      if (effect.isDirectory() && existsSync(join(effectsRoot, ns.name, effect.name, 'definition.js'))) {
        live.add(`${ns.name}/${effect.name}`)
      }
    }
  }
  return live
}

function files (dir) {
  return readdirSync(dir, { withFileTypes: true }).flatMap(entry => {
    const path = join(dir, entry.name)
    return entry.isDirectory() ? files(path) : [path]
  }).sort()
}
function recordDifference (label, a, b, location = '') {
  if (Object.is(a, b)) return
  if (a && b && typeof a === 'object' && typeof b === 'object') {
    if (Array.isArray(a) !== Array.isArray(b)) {
      errors.push(`${label}${location}: array/object mismatch`)
      return
    }
    if (Array.isArray(a)) {
      if (a.length !== b.length) errors.push(`${label}${location}: array length ${a.length} != ${b.length}`)
      for (let i = 0; i < Math.max(a.length, b.length); i++) recordDifference(label, a[i], b[i], `${location}[${i}]`)
    } else {
      const aKeys = Object.keys(a)
      const bKeys = Object.keys(b)
      if (aKeys.join('\0') !== bKeys.join('\0')) errors.push(`${label}${location}: key order/set ${JSON.stringify(aKeys)} != ${JSON.stringify(bKeys)}`)
      for (const key of new Set([...aKeys, ...bKeys])) recordDifference(label, a[key], b[key], `${location}.${key}`)
    }
    return
  }
  errors.push(`${label}${location}: ${JSON.stringify(a)} != ${JSON.stringify(b)}`)
}

const shaderRoot = join(reference, 'shaders')
const manifest = JSON.parse(readFileSync(join(shaderRoot, 'effects/manifest.json'), 'utf8'))
const { resolveStageIncludes } = await import(pathToFileURL(join(shaderRoot, 'src/portable/includes.js')).href)
const shaders = {}
for (const lang of ['wgsl', 'glsl']) {
  const sourceFiles = files(join(reference, 'shaders/effects')).filter(path => {
    const rel = relative(join(reference, 'shaders/effects'), path).replaceAll('\\', '/')
    return rel.includes(`/${lang}/`) && rel.endsWith(`.${lang}`)
  })
  for (const path of sourceFiles) {
    const rel = relative(join(reference, 'shaders/effects'), path).replaceAll('\\', '/')
    const outputRel = rel.replace(`/${lang}/`, '/')
    if (!existsSync(join(out, lang, outputRel))) errors.push(`${lang}/${outputRel}: missing from catalog`)
  }
  let matched = 0
  for (const path of files(join(out, lang))) {
    const rel = relative(join(out, lang), path).replaceAll('\\', '/')
    const pieces = rel.split('/')
    const program = pieces.pop()
    const source = join(reference, 'shaders/effects', ...pieces, lang, program)
    let expected
    try { expected = readFileSync(source) } catch { errors.push(`${lang}/${rel}: missing source ${source}`); continue }
    // The published shaders have the declared shared headers inlined. Use the
    // pinned loader to check the builder's independent expansion byte for byte.
    if (expected.includes('#include')) {
      const declaredIncludes = manifest[pieces.join('/')].includes ?? []
      const fileMap = new Map(declaredIncludes.map(p => [p, readFileSync(join(shaderRoot, p))]))
      const { expanded, diagnostics } = resolveStageIncludes({
        stagePath: `${lang}/${program}`, source: expected.toString('utf8'), language: lang, declaredIncludes, fileMap
      })
      if (diagnostics.length) {
        errors.push(`${lang}/${rel}: ${diagnostics.map(d => d.message).join(', ')}`)
        continue
      }
      expected = Buffer.from(expanded)
    }
    if (readFileSync(path).equals(expected)) matched++
    else errors.push(`${lang}/${rel}: byte difference from pinned source`)
  }
  shaders[lang] = `${matched}/${sourceFiles.length}`
}

const hooks = {}
const catalogEffects = new Set()
for (const path of files(join(out, 'effects'))) {
  const rel = relative(join(out, 'effects'), path).replaceAll('\\', '/')
  const actual = JSON.parse(readFileSync(path, 'utf8'))
  const key = rel.slice(0, -5)
  if (actual.jsHooks) hooks[key] = actual.jsHooks
  catalogEffects.add(key)
  let expected
  try {
    expected = JSON.parse(readFileSync(join(projected, rel), 'utf8'))
  } catch {
    errors.push(`effects/${rel}: missing from the projection of the pinned definitions`)
    continue
  }
  const before = errors.length
  recordDifference(`effects/${rel}`, actual, expected)
  if (errors.length === before) definitions++
}
const requiredHooks = {
  'render/meshRender': ['onUpdate'],
  'render/pointsBillboardRender': ['onUpdate'],
  'render/pointsRender': ['onUpdate'],
  'render/renderLandscape3d': ['onUpdate'],
  'render/renderLit3d': ['onUpdate'],
  'synth/media': ['onInit', 'onUpdate', 'setMediaDimensions']
}
// Additional onUpdate hooks are admitted only for the same renderer-owned
// program-camera capability that the backend implements.
for (const id of referenceEffects()) {
  const definition = join(reference, 'shaders/effects', id, 'definition.json')
  if (!existsSync(definition)) continue
  const capabilities = JSON.parse(readFileSync(definition, 'utf8')).capabilities
  if (capabilities?.length === 1 && capabilities[0].id === 'noisemaker/program-camera' && capabilities[0].version === 1) {
    requiredHooks[id] = ['onUpdate']
  }
}
const expectedHooks = Object.fromEntries(Object.keys(requiredHooks).sort().map(id => [id, requiredHooks[id]]))
recordDifference('jsHooks', hooks, expectedHooks)
const hooksMatched = Object.keys(expectedHooks)
  .filter(key => JSON.stringify(hooks[key]) === JSON.stringify(expectedHooks[key])).length
const live = referenceEffects()
const projectedEffects = new Set(files(projected).map(path => relative(projected, path).replaceAll('\\', '/').slice(0, -5)))
for (const key of live) {
  if (!catalogEffects.has(key)) errors.push(`effects/${key}: declared by the reference, missing from the catalog`)
  if (!projectedEffects.has(key)) errors.push(`effects/${key}: declared by the reference, missing from the projection`)
}
for (const key of catalogEffects) if (!live.has(key)) errors.push(`effects/${key}: in the catalog, not declared by the reference`)
if (live.size === 0) errors.push('definitions: the reference declares no effects')
// The runtime's own shaders, extracted again from the reference checkout.
const runtimeOut = mkdtempSync(join(tmpdir(), 'nm-catalog-runtime-'))
process.on('exit', () => rmSync(runtimeOut, { recursive: true, force: true }))
execFileSync(process.execPath, [join(root, 'tools/catalog/extract-runtime-shaders.mjs'),
  '--src', join(reference, 'shaders/src'), '--out', runtimeOut, '--sites', join(runtimeOut, 'sites.json')],
{ stdio: ['ignore', 'ignore', 'inherit'] })
// Every createShaderModule call in the runtime's source text either compiles a
// program's own source (`code: source` or `code: vertexSource` inside
// WebGPUBackend's compileComputeProgram and compileRenderProgram) or is one the
// extractor captured, and the name has no other use. The runtime's modules are
// parsed with the acorn that the reference itself bundles (shade-mcp's
// formats module, at the pin), loaded from a copy that exports its parser, so
// comments, strings and templates are never mistaken for calls.
const capturedSites = new Set(Object.values(JSON.parse(readFileSync(join(runtimeOut, 'sites.json'), 'utf8'))))
const acornBundle = join(reference, 'vendor/shade-mcp/formats/index.js')
const acornCopy = join(runtimeOut, 'acorn.mjs')
writeFileSync(acornCopy, readFileSync(acornBundle, 'utf8') + '\nexport { Parser as __acornParser };\n')
const { __acornParser: AcornParser } = await import(pathToFileURL(acornCopy).href)
const sourceSites = []
const programSites = []
for (const path of files(join(reference, 'shaders/src')).filter(path => path.endsWith('.js'))) {
  const rel = relative(join(reference, 'shaders/src'), path).replaceAll('\\', '/')
  let ast
  try {
    ast = AcornParser.parse(readFileSync(path, 'utf8'), { ecmaVersion: 'latest', sourceType: 'module', locations: true })
  } catch (error) {
    errors.push(`runtime: ${rel} does not parse: ${error.message}`)
    continue
  }
  // The name as the code spells it: an identifier, or a string or
  // substitution-free template used as a computed key.
  const staticName = node => node?.type === 'Identifier' ? node.name
    : node?.type === 'Literal' && typeof node.value === 'string' ? node.value
      : node?.type === 'TemplateLiteral' && node.expressions.length === 0 ? node.quasis[0].value.cooked : null
  const calls = new Set()
  const visit = (node, method) => {
    if (!node || typeof node.type !== 'string') return
    if (node.type === 'MethodDefinition' && node.key?.type === 'Identifier') method = node.key.name
    if (node.type === 'CallExpression' && node.callee.type === 'MemberExpression' &&
        staticName(node.callee.property) === 'createShaderModule') {
      const property = node.callee.property
      calls.add(property)
      const site = `${rel}:${property.loc.start.line}:${property.loc.start.column + 1}`
      // Only classify the program inputs that the pinned compiler supplies.
      const [argument] = node.arguments
      const code = node.arguments.length === 1 && argument.type === 'ObjectExpression' && argument.properties.length === 1
        ? argument.properties[0] : null
      const programForm = code?.type === 'Property' && !code.computed && !code.shorthand && !code.method && code.kind === 'init' &&
        code.key.type === 'Identifier' && code.key.name === 'code' &&
        code.value.type === 'Identifier' &&
        ((method === 'compileComputeProgram' && code.value.name === 'source') ||
         (method === 'compileRenderProgram' && ['mainSource', 'vertexSource'].includes(code.value.name)))
      if (rel === 'runtime/backends/webgpu.js' && !node.callee.computed && programForm) programSites.push(site)
      else sourceSites.push(site)
    }
    if (['Identifier', 'Literal', 'TemplateLiteral'].includes(node.type) && staticName(node) === 'createShaderModule' && !calls.has(node)) {
      errors.push(`runtime: ${rel}:${node.loc.start.line} uses createShaderModule other than by calling it`)
    }
    for (const key of Object.keys(node)) {
      if (key === 'loc') continue
      const child = node[key]
      if (Array.isArray(child)) child.forEach(item => visit(item, method))
      else if (child && typeof child === 'object') visit(child, method)
    }
  }
  visit(ast, null)
}
if (programSites.length !== 3) errors.push(`runtime: expected 3 compileProgram shader sites, found ${programSites.length} (${programSites.join(', ')})`)
for (const site of sourceSites) if (!capturedSites.has(site)) errors.push(`runtime: shader module at ${site} is not extracted`)
for (const site of capturedSites) if (!sourceSites.includes(site)) errors.push(`runtime: extracted site ${site} is not a createShaderModule call`)
const runtimeExpected = JSON.parse(readFileSync(join(runtimeOut, 'runtime/shaders.json'), 'utf8'))
const runtimePath = join(out, 'runtime/shaders.json')
const runtimeActual = existsSync(runtimePath) ? JSON.parse(readFileSync(runtimePath, 'utf8')) : null
const runtimeNames = Object.keys(runtimeExpected)
const runtimeMatched = runtimeNames.filter(name => runtimeActual?.[name] === runtimeExpected[name]).length
if (runtimeMatched !== runtimeNames.length || Object.keys(runtimeActual ?? {}).length !== runtimeNames.length) {
  errors.push(`runtime/shaders.json: ${runtimeMatched}/${runtimeNames.length} entries equal the reference's`)
}
for (const error of errors) console.error(error)
console.log(`CATALOG: wgsl ${shaders.wgsl}, glsl ${shaders.glsl}, definitions ${definitions}/${live.size}, hooks ${hooksMatched}/${Object.keys(expectedHooks).length}, runtime ${runtimeMatched}/${runtimeNames.length} (${capturedSites.size}/${sourceSites.length} shader sites)`)
if (errors.length) process.exitCode = 1
