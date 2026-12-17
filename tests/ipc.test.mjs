// Tests for the local control API: they drive the binary through its own
// unix socket, so nothing inside the process is mocked.
import test from 'node:test'
import assert from 'node:assert'
import { spawn } from 'node:child_process'
import http from 'node:http'
import { mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const BIN = process.env.CDSHNC_BIN || join(process.cwd(), 'build', 'c-dshnc')

function startClient (t) {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-'))
  const sock = join(dir, 'ctl.sock')
  const child = spawn(BIN, ['--listen', `unix:${sock}`], { stdio: ['ignore', 'pipe', 'pipe'] })
  const ready = new Promise((resolve, reject) => {
    let out = ''
    let err = ''
    child.stdout.on('data', (chunk) => {
      out += chunk
      if (out.includes('listening')) resolve(sock)
    })
    child.stderr.on('data', (chunk) => { err += chunk })
    child.on('exit', (code) => reject(new Error(`client exited early (${code}): ${err}`)))
  })
  t.after(() => {
    child.kill('SIGTERM')
    rmSync(dir, { recursive: true, force: true })
  })
  return { child, sock, ready }
}

function call (sock, method, path, body) {
  return new Promise((resolve, reject) => {
    const payload = body === undefined ? null : Buffer.from(typeof body === 'string' ? body : JSON.stringify(body))
    const req = http.request({
      socketPath: sock,
      method,
      path,
      headers: payload ? { 'content-type': 'application/json', 'content-length': payload.length } : {},
    }, (res) => {
      const chunks = []
      res.on('data', (c) => chunks.push(c))
      res.on('end', () => {
        const text = Buffer.concat(chunks).toString('utf8')
        let json = null
        try { json = JSON.parse(text) } catch {}
        resolve({ status: res.statusCode, headers: res.headers, text, json })
      })
    })
    req.on('error', reject)
    if (payload) req.write(payload)
    req.end()
  })
}

test('status over the unix socket', async (t) => {
  const { sock, ready } = startClient(t)
  await ready
  const res = await call(sock, 'GET', '/api/status')
  assert.strictEqual(res.status, 200)
  assert.strictEqual(res.json.version !== undefined, true)
  assert.strictEqual(res.json.listen, `unix:${sock}`)
  assert.strictEqual(res.json.epoch, null)
  assert.strictEqual(res.json.maxCommandNo, 0)
  assert.strictEqual(res.json.wsConnected, false)
  assert.ok(res.json.pid > 0)
})

test('rpc dispatches to registered methods', async (t) => {
  const { sock, ready } = startClient(t)
  await ready

  const list = await call(sock, 'POST', '/rpc', { id: 1, method: 'rpc.list' })
  assert.strictEqual(list.status, 200)
  assert.strictEqual(list.json.id, 1)
  const names = list.json.result.map((m) => m.name)
  assert.ok(names.includes('status.get'))
  assert.ok(names.includes('ping'))

  const status = await call(sock, 'POST', '/rpc', { id: 'abc', method: 'status.get', params: {} })
  assert.strictEqual(status.status, 200)
  assert.strictEqual(status.json.id, 'abc')
  assert.strictEqual(status.json.result.listen, `unix:${sock}`)

  const ping = await call(sock, 'POST', '/rpc', { method: 'ping' })
  assert.strictEqual(ping.status, 200)
  assert.deepStrictEqual(ping.json.result, { pong: true })
  assert.strictEqual(ping.json.id, null)
})

test('rpc reports unknown methods and malformed bodies', async (t) => {
  const { sock, ready } = startClient(t)
  await ready

  const unknown = await call(sock, 'POST', '/rpc', { id: 7, method: 'no.such.method' })
  assert.strictEqual(unknown.json.id, 7)
  assert.strictEqual(unknown.json.error.code, 'unknown_method')

  const silent = await call(sock, 'POST', '/rpc', { id: 8 })
  assert.strictEqual(silent.json.error.code, 'bad_request')

  const broken = await call(sock, 'POST', '/rpc', '{"id":1,')
  assert.strictEqual(broken.status, 400)
  assert.strictEqual(broken.json.error.code, 'bad_request')

  const params = await call(sock, 'POST', '/rpc', { id: 9, method: 'status.get', params: [1] })
  assert.strictEqual(params.json.error.code, 'bad_args')

  const missing = await call(sock, 'GET', '/nope')
  assert.strictEqual(missing.status, 404)
})

test('SIGTERM stops the client and removes the socket', async (t) => {
  const { child, sock, ready } = startClient(t)
  await ready
  const exited = new Promise((resolve) => child.on('exit', (code) => resolve(code)))
  child.kill('SIGTERM')
  const code = await exited
  assert.strictEqual(code, 0)
  await assert.rejects(call(sock, 'GET', '/api/status'), /ENOENT|ECONNREFUSED/)
})
