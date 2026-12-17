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

function startClient (t, extraArgs = [], env = {}) {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-'))
  const sock = join(dir, 'ctl.sock')
  const child = spawn(BIN, ['--listen', `unix:${sock}`, ...extraArgs], {
    stdio: ['ignore', 'pipe', 'pipe'],
    env: { ...process.env, DSHNC_HOME: dir, ...env },
  })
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

test('test methods are off unless enabled at runtime', async (t) => {
  const off = startClient(t)
  await off.ready
  const hidden = await call(off.sock, 'POST', '/rpc', { id: 1, method: 'test.echo', params: { value: 'x' } })
  assert.strictEqual(hidden.json.error.code, 'unknown_method')
  const listOff = await call(off.sock, 'POST', '/rpc', { id: 2, method: 'rpc.list' })
  assert.ok(!listOff.json.result.some((m) => m.name.startsWith('test.')))

  const on = startClient(t, ['--test-api'])
  await on.ready
  const listed = await call(on.sock, 'POST', '/rpc', { id: 3, method: 'rpc.list' })
  assert.ok(listed.json.result.some((m) => m.name === 'test.echo'))
  const echo = await call(on.sock, 'POST', '/rpc', { id: 4, method: 'test.echo', params: { value: 'x' } })
  assert.deepStrictEqual(echo.json.result, { echo: 'x' })
  const set = await call(on.sock, 'POST', '/rpc', { id: 5, method: 'test.setstate', params: { epoch: 3, clientEpoch: 9, maxCommandNo: 42, wsConnected: true } })
  assert.strictEqual(set.json.result.epoch, 3)
  assert.strictEqual(set.json.result.maxCommandNo, 42)
  assert.strictEqual(set.json.result.wsConnected, true)

  const fromEnv = startClient(t, [], { CDSHNC_TEST_API: '1' })
  await fromEnv.ready
  const viaEnv = await call(fromEnv.sock, 'POST', '/rpc', { id: 6, method: 'test.echo', params: { value: 5 } })
  assert.deepStrictEqual(viaEnv.json.result, { echo: '5' })
})

test('unicode and \\u escapes survive the control API JSON', async (t) => {
  const { sock, ready } = startClient(t, ['--test-api'])
  await ready

  const direct = await call(sock, 'POST', '/rpc', { id: 1, method: 'test.echo', params: { value: 'привет мир' } })
  assert.strictEqual(direct.status, 200)
  assert.deepStrictEqual(direct.json.result, { echo: 'привет мир' })

  const emoji = await call(sock, 'POST', '/rpc', { id: 2, method: 'test.echo', params: { value: '😀 ёж' } })
  assert.deepStrictEqual(emoji.json.result, { echo: '😀 ёж' })

  // raw escapes in the request body: \uXXXX (Cyrillic) and a surrogate pair (emoji)
  const raw = '{"id":3,"method":"test.echo","params":{"value":"\\u043f\\u0440\\u0438\\u0432\\u0435\\u0442 \\ud83d\\ude00"}}'
  const escaped = await call(sock, 'POST', '/rpc', raw)
  assert.strictEqual(escaped.status, 200)
  assert.deepStrictEqual(escaped.json.result, { echo: 'привет 😀' })

  // the answer is UTF-8 JSON, not \u-escaped: the bytes of the word come through as is
  assert.ok(escaped.text.includes('привет 😀'))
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
