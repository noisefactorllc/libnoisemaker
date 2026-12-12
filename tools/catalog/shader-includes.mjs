import { readFileSync } from 'node:fs'
import { isAbsolute, relative, resolve } from 'node:path'

function normalizeSharedIncludePath (rawPath) {
  if (typeof rawPath !== 'string' || rawPath.length === 0) {
    throw new Error('Invalid shader include path: empty path')
  }
  if (rawPath.includes('\\') || rawPath.startsWith('/') || /^[A-Za-z]:/.test(rawPath)) {
    throw new Error(`Invalid shader include path (absolute or backslash not allowed): ${rawPath}`)
  }
  const segments = rawPath.split('/')
  if (segments.some(seg => seg === '' || seg === '.' || seg === '..')) {
    throw new Error(`Invalid shader include path (traversal or empty segment): ${rawPath}`)
  }
  const rel = segments[0] === 'shared' ? segments.slice(1).join('/') : rawPath
  if (!rel) {
    throw new Error(`Invalid shader include path: ${rawPath}`)
  }
  return rel
}

function resolveUnderSharedRoot (sharedRoot, rawPath) {
  const rel = normalizeSharedIncludePath(rawPath)
  const root = resolve(sharedRoot)
  const candidate = resolve(root, rel)
  const diff = relative(root, candidate)
  if (!diff || diff.startsWith('..') || isAbsolute(diff)) {
    throw new Error(`Shader include escapes shared root: ${rawPath}`)
  }
  return candidate
}

function scanNonCommentIncludeLine (line) {
  // Assumes line starts outside any block comment.
  const trimmed = line.trimStart()
  if (!trimmed.startsWith('#include')) return null
  const afterDirective = trimmed.slice('#include'.length)
  if (afterDirective.length > 0 && !/^[ \t]/.test(afterDirective)) return null
  const rest = afterDirective.trimStart()
  if (!rest.startsWith('"')) {
    throw new Error(`Malformed #include directive: ${line.trim()}`)
  }
  const closeQuote = rest.indexOf('"', 1)
  if (closeQuote < 0) {
    throw new Error(`Unterminated #include directive: ${line.trim()}`)
  }
  const trailing = rest.slice(closeQuote + 1)
  if (trailing.trim().length > 0) {
    throw new Error(`Unexpected trailing tokens or comments on #include line: ${line.trim()}`)
  }
  return rest.slice(1, closeQuote)
}

function assertNoVersionDirective (headerSource, rawPath) {
  let inBlock = false
  for (const line of headerSource.split(/\r?\n/)) {
    let i = 0
    let code = ''
    while (i < line.length) {
      if (inBlock) {
        const end = line.indexOf('*/', i)
        if (end < 0) { i = line.length; break }
        inBlock = false
        i = end + 2
      } else if (line[i] === '/' && line[i + 1] === '/') {
        break
      } else if (line[i] === '/' && line[i + 1] === '*') {
        inBlock = true
        i += 2
      } else {
        code += line[i++]
      }
    }
    if (/^[ \t]*#version\b/.test(code)) {
      throw new Error(`Included shader header must not contain #version: ${rawPath}`)
    }
  }
}

export function expandShaderIncludes (source, sharedRoot, state = null) {
  if (!source.includes('#include')) return source
  const active = state?.active ?? new Set()
  const included = state?.included ?? new Set()

  const lines = source.split('\n')
  const out = []
  let inBlockComment = false

  for (const rawLine of lines) {
    const line = rawLine.endsWith('\r') ? rawLine.slice(0, -1) : rawLine
    if (!inBlockComment) {
      const includeTarget = scanNonCommentIncludeLine(line)
      if (includeTarget !== null) {
        const resolved = resolveUnderSharedRoot(sharedRoot, includeTarget)
        if (active.has(resolved)) {
          throw new Error(`Cyclic shader include: ${includeTarget} (${resolved})`)
        }
        if (included.has(resolved)) {
          throw new Error(`Duplicate shader include: ${includeTarget} (${resolved})`)
        }
        let body
        try {
          body = readFileSync(resolved, 'utf8')
        } catch {
          throw new Error(`Missing shader include: ${includeTarget} (resolved ${resolved})`)
        }
        assertNoVersionDirective(body, includeTarget)
        active.add(resolved)
        included.add(resolved)
        const expanded = expandShaderIncludes(body, sharedRoot, { active, included })
        active.delete(resolved)
        // The include line's own newline gives way to the one that ends the
        // header, as the reference splices it.
        out.push(expanded.endsWith('\n') ? expanded.slice(0, -1) : expanded)
        continue
      }
    }

    // Advance block comment state across this non-include line.
    let i = 0
    while (i < line.length) {
      if (inBlockComment) {
        const end = line.indexOf('*/', i)
        if (end < 0) break
        inBlockComment = false
        i = end + 2
      } else if (line[i] === '/' && line[i + 1] === '/') {
        break
      } else if (line[i] === '/' && line[i + 1] === '*') {
        inBlockComment = true
        i += 2
      } else {
        i++
      }
    }
    out.push(rawLine)
  }

  return out.join('\n')
}
