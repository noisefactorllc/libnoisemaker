#!/usr/bin/env node
// extract-runtime-shaders.mjs — the WGSL the reference WebGPU backend compiles
// for itself: the default vertex stage, mip resampling, the blit to the canvas,
// the compute buffer-to-texture copy, media conversion and frame export. They are
// constants inside its modules, so they are captured by running the backend's
// own methods on a device that records createShaderModule, not by reading its
// source text.
//
//   node tools/catalog/extract-runtime-shaders.mjs (--cache <catalog cache> | --src <shaders/src>) --out <catalog dir>
//     [--sites <file>]
//
// Writes <catalog dir>/runtime/shaders.json. The build reads the pinned source
// cache (fetch-catalog.mjs); check-catalog.mjs runs it on the reference checkout
// and, with --sites, gets the source line and column of each captured
// createShaderModule call to compare with the calls it finds in the source.
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..')
const argv = process.argv.slice(2)
function option (name) {
  const index = argv.indexOf(name)
  if (index < 0) return null
  if (!argv[index + 1]) throw new Error(`${name} requires a directory`)
  return resolve(argv[index + 1])
}
const lock = JSON.parse(readFileSync(join(root, 'parity/reference.json'), 'utf8'))
const cache = option('--cache')
const src = cache ? join(cache, lock.version, 'source', lock.commit, 'shaders/src') : option('--src')
const outDir = option('--out')
const sitesPath = option('--sites')
if (!src || !outDir) throw new Error('usage: extract-runtime-shaders.mjs (--cache DIR | --src DIR) --out DIR')

globalThis.GPUBufferUsage ??= { MAP_READ: 1, MAP_WRITE: 2, COPY_SRC: 4, COPY_DST: 8, INDEX: 16, VERTEX: 32, UNIFORM: 64, STORAGE: 128, INDIRECT: 256, QUERY_RESOLVE: 512 }
globalThis.GPUTextureUsage ??= { COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16 }
globalThis.GPUShaderStage ??= { VERTEX: 1, FRAGMENT: 2, COMPUTE: 4 }
globalThis.GPUMapMode ??= { READ: 1, WRITE: 2 }
const defaults = await import(pathToFileURL(join(src, 'runtime/default-shaders.js')).href)
const { WebGPUBackend } = await import(pathToFileURL(join(src, 'runtime/backends/webgpu.js')).href)
const { WebGPUFrameExportAdapter } = await import(pathToFileURL(join(src, 'runtime/backends/webgpu-frame-export.js')).href)

// Every member of the device and of what it returns is a callable stub, except
// createShaderModule, which records the code it is given.
const codes = []
const sites = []
const labels = []
const srcUrl = pathToFileURL(src).href + '/'
const stub = () => new Proxy(function () {}, {
  get: (_, key) => key === 'then' ? undefined : stub(),
  apply: () => stub()
})
const device = new Proxy({}, {
  get: (_, key) => {
    if (key === 'createShaderModule') {
      return ({ code, label }) => {
        labels.push(label)
        // The caller's frame: "at Class.method (file:///…/shaders/src/<path>:<line>:<column>)".
        const caller = new Error().stack.split('\n')[2] ?? ''
        const match = caller.match(/\((.*):(\d+):(\d+)\)$/) ?? caller.match(/at (.*):(\d+):(\d+)$/)
        sites.push(match && match[1].startsWith(srcUrl) ? `${match[1].slice(srcUrl.length)}:${match[2]}:${match[3]}` : caller.trim())
        codes.push(code)
        return stub()
      }
    }
    if (key === 'popErrorScope') return async () => null
    if (key === 'limits') return {}
    return stub()
  }
})
const backend = new WebGPUBackend(device, null)
const frameExport = new WebGPUFrameExportAdapter(backend, globalThis)
const captured = {}
const capture = (name, run) => {
  const before = codes.length
  run()
  if (codes.length !== before + 1) throw new Error(`${name}: expected one shader module, got ${codes.length - before}`)
  captured[name] = sites[before]
  return codes[before]
}
const shaders = {
  defaultVertexEntryPoint: defaults.DEFAULT_VERTEX_ENTRY_POINT,
  defaultFragmentEntryPoint: defaults.DEFAULT_FRAGMENT_ENTRY_POINT,
  defaultVertex: capture('defaultVertex', () => backend.getDefaultVertexModule()),
  resample: capture('resample', () => backend.getResamplePipeline('rgba16float', 'fsMip')),
  blit: capture('blit', () => backend.getBlitPipeline()),
  bufferToTexture: capture('bufferToTexture', () => backend.getBufferToTextureRenderPipeline('rgba16float')),
  mediaDisplayP3: capture('mediaDisplayP3', () => backend._createMediaDisplayP3Pipeline()),
  frameExportResolve: capture('frameExportResolve', () => {
    frameExport._ensureShared(globalThis)
    // Earlier pins built the byte pipeline in _ensureShared.
    frameExport._ensureBytePipelines?.()
  }),
  frameExportDisplayP3: capture('frameExportDisplayP3', () => frameExport._ensureDisplayP3Pipelines('straight'))
}
if (typeof frameExport._floatPipelines === 'function') {
  shaders.frameExportFloat = capture('frameExportFloat', () => frameExport._floatPipelines({ colorSpace: 'srgb', alphaMode: 'straight' }))
}
// A single creation site can compile several named shaders.
function collect (start, prefix) {
  if (start === codes.length) throw new Error(prefix + ': no shaders captured')
  for (let i = start; i < codes.length; i++) {
    const key = prefix + '/' + labels[i]
    if (!labels[i] || Object.hasOwn(shaders, key)) throw new Error('missing or duplicate shader label: ' + key)
    captured[key] = sites[i]
    shaders[key] = codes[i]
  }
}
const gaussianPath = join(src, 'rendering/gaussian-passes.js')
if (existsSync(gaussianPath)) {
  const { createGaussianGPU } = await import(pathToFileURL(gaussianPath).href)
  const start = codes.length
  createGaussianGPU({ device: { ...device, createShaderModule: device.createShaderModule,
    createBindGroupLayout: stub, createPipelineLayout: stub, createRenderPipeline: stub }, queue: {} })
  collect(start, 'gaussian')
}
const pointPath = join(src, 'runtime/point-resource.js')
if (existsSync(pointPath)) {
  const points = await import(pathToFileURL(pointPath).href)
  const textures = new Map(['src', 'a', 'b', 'out'].map(id => [id, {
    format: id === 'src' ? 'rgba8' : 'rgba32f', width: 1, height: 1, view: {}
  }]))
  const source = { device, textures, queue: { submit () {}, async onSubmittedWorkDone () {} } }
  const start = codes.length
  await points.runLegacyRgba8ToLinearGpuPass(source, 'src', 'out')
  await points.runUnfilteredRgba32fCopyGpuPass(source, 'a', 'out')
  await points.runPointIdCompareGpuPass(source, 'a', 'b', 'out')
  collect(start, 'points')
}
if (shaders.defaultVertex !== defaults.DEFAULT_VERTEX_SHADER_WGSL) throw new Error('default vertex module is not DEFAULT_VERTEX_SHADER_WGSL')
for (const [name, value] of Object.entries(shaders)) {
  if (typeof value !== 'string' || !value) throw new Error(`${name}: not captured`)
}
mkdirSync(join(outDir, 'runtime'), { recursive: true })
writeFileSync(join(outDir, 'runtime/shaders.json'), JSON.stringify(shaders, null, 2) + '\n')
if (sitesPath) writeFileSync(sitesPath, JSON.stringify(captured, null, 2) + '\n')
console.log(`RUNTIME SHADERS: ${Object.keys(shaders).length} entries`)
