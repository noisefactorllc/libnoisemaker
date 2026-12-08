#!/usr/bin/env node
// Build or verify the immutable bundled legacy 1.x shader/catalog editions
// (data/legacy_1x/{editions.json,catalog.json,shaders.json}) from immutable
// upstream release tags (v1.5.48, v1.0.359, v1.0.353).

import { createHash } from 'node:crypto'
import { execFileSync } from 'node:child_process'
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..')
const outDir = join(root, 'data/legacy_1x')

const EDITIONS = [
  { version: '1.5.48', tag: 'v1.5.48' },
  { version: '1.0.359', tag: 'v1.0.359' },
  { version: '1.0.353', tag: 'v1.0.353' },
]

const LINE_MAP = {
  '1': '1.5.48',
  '1.5': '1.5.48',
  '1.0': '1.0.359',
}

function sha256 (text) {
  return createHash('sha256').update(text, 'utf8').digest('hex')
}

function projectGlobal (spec) {
  const out = {}
  if (spec.type !== undefined) out.type = spec.type
  if (spec.default !== undefined) out.default = spec.default
  if (spec.uniform !== undefined) out.uniform = spec.uniform
  if (spec.enum !== undefined) out.enum = spec.enum
  if (spec.enumPath !== undefined) out.enumPath = spec.enumPath
  if (spec.define !== undefined) out.define = spec.define
  if (spec.min !== undefined) out.min = spec.min
  if (spec.max !== undefined) out.max = spec.max
  if (spec.zero !== undefined) out.zero = spec.zero
  if (spec.choices !== undefined) out.choices = spec.choices
  if (spec.displayOrder !== undefined) out.displayOrder = spec.displayOrder
  if (spec.unset !== undefined) out.unset = spec.unset
  if (spec.inheritsSeed !== undefined) out.inheritsSeed = spec.inheritsSeed
  if (spec.colorModeUniform !== undefined) out.colorModeUniform = spec.colorModeUniform
  if (spec.ui?.control !== undefined || spec.ui?.hidden === true || spec.ui?.format !== undefined) {
    out.ui = {}
    if (spec.ui.control !== undefined) out.ui.control = spec.ui.control
    if (spec.ui.hidden === true) out.ui.hidden = true
    if (spec.ui.format !== undefined) out.ui.format = spec.ui.format
  }
  return out
}

function projectGlobals (globals) {
  if (!globals) return {}
  const out = {}
  for (const [key, spec] of Object.entries(globals)) {
    out[key] = projectGlobal(spec)
  }
  return out
}

function projectPass (pass) {
  const out = { name: pass.name, program: pass.program }
  out.inputs = pass.inputs || {}
  if (pass.uniforms !== undefined) out.uniforms = pass.uniforms
  out.outputs = pass.outputs || {}
  if (pass.drawMode !== undefined) out.drawMode = pass.drawMode
  if (pass.drawBuffers !== undefined) out.drawBuffers = pass.drawBuffers
  if (pass.viewport !== undefined) out.viewport = pass.viewport
  if (pass.count !== undefined) out.count = pass.count
  if (pass.countUniform !== undefined) out.countUniform = pass.countUniform
  if (pass.repeat !== undefined) out.repeat = pass.repeat
  if (pass.blend !== undefined) out.blend = pass.blend
  if (pass.conditions !== undefined) out.conditions = pass.conditions
  if (pass.defines !== undefined) out.defines = pass.defines
  if (pass.clear !== undefined) out.clear = pass.clear
  if (pass.type !== undefined) out.type = pass.type
  if (pass.entryPoint !== undefined) out.entryPoint = pass.entryPoint
  if (pass.workgroups !== undefined) out.workgroups = pass.workgroups
  if (pass.storageBuffers !== undefined) out.storageBuffers = pass.storageBuffers
  if (pass.storageTextures !== undefined) out.storageTextures = pass.storageTextures
  return out
}

function projectTextures (textures, is3D) {
  if (!textures) return undefined
  const out = {}
  for (const [id, spec] of Object.entries(textures)) {
    const t = {}
    if (spec.width !== undefined) t.width = spec.width
    if (spec.height !== undefined) t.height = spec.height
    if (spec.depth !== undefined) t.depth = spec.depth
    if (is3D || spec.is3D) t.is3D = true
    if (spec.mipmaps !== undefined) t.mipmaps = spec.mipmaps
    if (spec.persistent !== undefined) t.persistent = spec.persistent
    if (spec.filter !== undefined) t.filter = spec.filter
    if (spec.format !== undefined) t.format = spec.format
    out[id] = t
  }
  return out
}

function convertEffect (instance, namespace, name, manifest) {
  const func = instance.func || name
  const def = {
    name: instance.name || func,
    namespace: instance.namespace || namespace,
    func,
  }
  def.sourceNamespace = instance.namespace === undefined ? null : instance.namespace
  const mkey = `${namespace}/${name}`
  const mentry = manifest[mkey]
  def.starter = !!(mentry && mentry.starter)
  if (instance.tags) def.tags = instance.tags
  if (instance.description) def.description = instance.description
  if (instance.paramAliases) def.paramAliases = instance.paramAliases
  def.globals = projectGlobals(instance.globals)
  const rawPasses = Array.isArray(instance.passes)
    ? instance.passes
    : (instance.passes && typeof instance.passes === 'object'
        ? Object.entries(instance.passes).map(([passName, passSpec]) => ({ name: passName, ...passSpec }))
        : [])
  def.passes = rawPasses.map(projectPass)
  def.textures = projectTextures(instance.textures, false) || {}
  if (instance.uniformLayout) def.uniformLayout = instance.uniformLayout
  if (instance.uniformLayouts) def.uniformLayouts = instance.uniformLayouts
  if (instance.textures3d) {
    Object.assign(def.textures, projectTextures(instance.textures3d, true))
  }
  if (instance.defaultProgram !== undefined) def.defaultProgram = instance.defaultProgram
  if (instance.outputTex !== undefined) def.outputTex = instance.outputTex
  if (instance.outputTex3d !== undefined) def.outputTex3d = instance.outputTex3d
  if (instance.outputGeo !== undefined) def.outputGeo = instance.outputGeo
  if (instance.outputXyz !== undefined) def.outputXyz = instance.outputXyz
  if (instance.outputVel !== undefined) def.outputVel = instance.outputVel
  if (instance.outputRgba !== undefined) def.outputRgba = instance.outputRgba
  if (instance.externalTexture !== undefined) def.externalTexture = instance.externalTexture
  if (instance.externalMesh !== undefined) def.externalMesh = instance.externalMesh
  if (instance.builtinMeshes !== undefined) {
    def.builtinMeshes = Object.entries(instance.builtinMeshes).map(([mName, mPath]) => ({ name: mName, path: mPath }))
  }
  if (instance.hidden) def.hidden = true
  if (instance.deprecatedBy) def.deprecatedBy = instance.deprecatedBy
  return def
}

function findNoisemakerRepo () {
  const idx = process.argv.indexOf('--noisemaker')
  if (idx >= 0 && process.argv[idx + 1]) return resolve(process.argv[idx + 1])
  if (process.env.NM_LEGACY_SOURCE_REPO) return resolve(process.env.NM_LEGACY_SOURCE_REPO)
  const candidates = [
    resolve(root, '../noisemaker'),
    resolve(root, '.cache/reference'),
  ]
  for (const dir of candidates) {
    if (existsSync(join(dir, '.git'))) return dir
  }
  throw new Error('Could not locate noisemaker git repository; pass --noisemaker <dir>')
}

async function extractEdition (repoDir, { version, tag }, catalogBlobs, shaderBlobs) {
  const revision = execFileSync('git', ['-C', repoDir, 'rev-parse', `${tag}^{commit}`], { encoding: 'utf8' }).trim()
  const staging = mkdtempSync(join(tmpdir(), `nm-legacy-${version}-`))
  try {
    const tarBuf = execFileSync('git', ['-C', repoDir, 'archive', '--format=tar', revision, 'shaders/effects', 'shaders/src', 'share/palettes.json'], {
      maxBuffer: 1 << 29,
    })
    execFileSync('tar', ['-xf', '-', '-C', staging], { input: tarBuf })
    const effectsDir = join(staging, 'shaders/effects')
    const manifest = JSON.parse(readFileSync(join(effectsDir, 'manifest.json'), 'utf8'))
    const ids = Object.keys(manifest).sort()
    const effects = []

    for (const id of ids) {
      const [namespace, name] = id.split('/')
      const defPath = join(effectsDir, namespace, name, 'definition.js')
      const mod = await import(pathToFileURL(defPath).href)
      const val = mod.default
      const instance = typeof val === 'function' ? new val() : val
      if (!instance) throw new Error(`${tag} ${id}: missing default export`)
      const def = convertEffect(instance, namespace, name, manifest)
      const defJson = JSON.stringify(def)
      const defHash = sha256(defJson)
      catalogBlobs[defHash] = defJson

      const wgslDir = join(effectsDir, namespace, name, 'wgsl')
      const programs = {}
      if (existsSync(wgslDir)) {
        const files = readdirSync(wgslDir).filter(f => f.endsWith('.wgsl')).sort()
        for (const file of files) {
          const prog = file.slice(0, -'.wgsl'.length)
          const src = readFileSync(join(wgslDir, file), 'utf8').replace(/\r\n/g, '\n')
          const h = sha256(src)
          shaderBlobs[h] = src
          programs[prog] = h
        }
      }
      effects.push({
        key: id,
        namespace: def.namespace,
        name,
        func: def.func,
        defHash,
        shaders: programs,
      })
    }

    if (effects.length === 0) throw new Error(`${tag}: extracted 0 effects`)
    const digestInput = JSON.stringify({ version, tag, revision, effects })
    return {
      edition: version,
      tag,
      revision,
      contentDigest: sha256(digestInput),
      effects,
    }
  } finally {
    rmSync(staging, { recursive: true, force: true })
  }
}

function verifyExisting () {
  const editionsPath = join(outDir, 'editions.json')
  const catalogPath = join(outDir, 'catalog.json')
  const shadersPath = join(outDir, 'shaders.json')
  for (const p of [editionsPath, catalogPath, shadersPath]) {
    if (!existsSync(p)) throw new Error(`Missing bundled legacy 1.x artifact: ${p}`)
  }
  const editionsDoc = JSON.parse(readFileSync(editionsPath, 'utf8'))
  const catalogBlobs = JSON.parse(readFileSync(catalogPath, 'utf8'))
  const shaderBlobs = JSON.parse(readFileSync(shadersPath, 'utf8'))

  for (const [k, v] of Object.entries(LINE_MAP)) {
    if (editionsDoc.lineMap?.[k] !== v) {
      throw new Error(`lineMap['${k}'] mismatch: expected '${v}', got '${editionsDoc.lineMap?.[k]}'`)
    }
  }
  for (const { version, tag } of EDITIONS) {
    const ed = editionsDoc.editions?.[version]
    if (!ed) throw new Error(`Missing edition ${version}`)
    if (ed.tag !== tag) throw new Error(`Edition ${version} tag mismatch: ${ed.tag}`)
    if (!Array.isArray(ed.effects) || ed.effects.length === 0) {
      throw new Error(`Edition ${version} has no effects`)
    }
    for (const ref of ed.effects) {
      const defRaw = catalogBlobs[ref.defHash]
      if (typeof defRaw !== 'string' || sha256(defRaw) !== ref.defHash) {
        throw new Error(`Edition ${version} ${ref.key}: corrupt catalog blob ${ref.defHash}`)
      }
      for (const [prog, h] of Object.entries(ref.shaders || {})) {
        const src = shaderBlobs[h]
        if (typeof src !== 'string' || sha256(src) !== h) {
          throw new Error(`Edition ${version} ${ref.key}/${prog}: corrupt shader blob ${h}`)
        }
      }
    }
    const digest = sha256(JSON.stringify({ version, tag: ed.tag, revision: ed.revision, effects: ed.effects }))
    if (digest !== ed.contentDigest) {
      throw new Error(`Edition ${version} contentDigest mismatch`)
    }
  }
  console.log(
    `Verified ${EDITIONS.length} immutable legacy 1.x editions (${Object.keys(catalogBlobs).length} unique definitions, ${Object.keys(shaderBlobs).length} unique WGSL shaders)`
  )
}

async function main () {
  if (process.argv.includes('--check')) {
    verifyExisting()
    return
  }
  const repoDir = findNoisemakerRepo()
  const catalogBlobs = {}
  const shaderBlobs = {}
  const editions = {}

  for (const entry of EDITIONS) {
    editions[entry.version] = await extractEdition(repoDir, entry, catalogBlobs, shaderBlobs)
  }

  const sortedCatalog = Object.fromEntries(Object.entries(catalogBlobs).sort(([a], [b]) => a.localeCompare(b)))
  const sortedShaders = Object.fromEntries(Object.entries(shaderBlobs).sort(([a], [b]) => a.localeCompare(b)))
  const editionsDoc = {
    schema: 'noisemaker-legacy-1x-v1',
    lineMap: LINE_MAP,
    editions,
  }

  mkdirSync(outDir, { recursive: true })
  writeFileSync(join(outDir, 'editions.json'), JSON.stringify(editionsDoc, null, 2) + '\n')
  writeFileSync(join(outDir, 'catalog.json'), JSON.stringify(sortedCatalog, null, 2) + '\n')
  writeFileSync(join(outDir, 'shaders.json'), JSON.stringify(sortedShaders, null, 2) + '\n')
  verifyExisting()
}

await main()
