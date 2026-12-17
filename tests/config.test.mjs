// Config and control-API auth: the config file is the same YAML the JS client
// uses, plus the `control` key; tests read it back through /api/status.
import test from 'node:test'
import assert from 'node:assert'
import { spawn } from 'node:child_process'
import http from 'node:http'
import { mkdtempSync, rmSync, writeFileSync, statSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const BIN = process.env.CDSHNC_BIN || join(process.cwd(), 'build', 'c-dshnc')

function makeHome (t, configYaml, credentialsYaml) {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-cfg-'))
  if (configYaml !== undefined) writeFileSync(join(dir, 'config.yaml'), configYaml)
  if (credentialsYaml !== undefined) writeFileSync(join(dir, 'credentials.yaml'), credentialsYaml)
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  return dir
}

function startClient (t, { home, args = [], env = {} }) {
  const child = spawn(BIN, args, {
    stdio: ['ignore', 'pipe', 'pipe'],
    env: { ...process.env, DSHNC_HOME: home, ...env },
  })
  const ready = new Promise((resolve, reject) => {
    let out = ''
    let err = ''
    child.stdout.on('data', (chunk) => {
      out += chunk
      if (out.includes('listening')) resolve(out.trim().split('\n')[0])
    })
    child.stderr.on('data', (chunk) => { err += chunk })
    child.on('exit', (code) => reject(new Error(`client exited early (${code}): ${err}`)))
  })
  t.after(() => child.kill('SIGTERM'))
  return { child, ready }
}

function call (sock, method, path, body, headers = {}) {
  return new Promise((resolve, reject) => {
    const payload = body === undefined ? null : Buffer.from(JSON.stringify(body))
    const req = http.request({
      socketPath: sock,
      method,
      path,
      headers: {
        ...(payload ? { 'content-type': 'application/json', 'content-length': payload.length } : {}),
        ...headers,
      },
    }, (res) => {
      const chunks = []
      res.on('data', (c) => chunks.push(c))
      res.on('end', () => {
        const text = Buffer.concat(chunks).toString('utf8')
        let json = null
        try { json = JSON.parse(text) } catch {}
        resolve({ status: res.statusCode, json, text })
      })
    })
    req.on('error', reject)
    if (payload) req.write(payload)
    req.end()
  })
}

test('the config file names the control socket and the rules are read', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-sock-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const sock = join(dir, 'ctl.sock')
  const home = makeHome(t, [
    'server: https://dsh.example/dsh-nodes',
    'name: nbw',
    'workdir: /tmp/wd',
    `control: unix:${sock}`,
    'max: ro',
    'base: ro',
    'approver: local',
    'pingInterval: 15',
    'maxPingIntervalFactor: 10',
    'roots: [/tmp/a, /tmp/b]',
    '',
  ].join('\n'), [
    'servers:',
    '  - url: https://dsh.example/dsh-nodes',
    '    token: secret-token',
    '',
  ].join('\n'))

  const { ready } = startClient(t, { home })
  const line = await ready
  assert.strictEqual(line, `listening unix:${sock}`)

  const res = await call(sock, 'GET', '/api/status')
  assert.strictEqual(res.status, 200)
  assert.strictEqual(res.json.server, 'https://dsh.example/dsh-nodes')
  assert.strictEqual(res.json.hasToken, true)
  assert.strictEqual(res.json.workdir, '/tmp/wd')
  assert.strictEqual(res.json.max, 'ro')
  assert.strictEqual(res.json.base, 'ro')
  assert.strictEqual(res.json.approver, 'local')
  assert.strictEqual(res.json.pingInterval, 15)
  assert.strictEqual(res.json.maxPingIntervalFactor, 10)
  assert.strictEqual(res.json.controlToken, false)

  // the socket is the owner's only
  assert.strictEqual(statSync(sock).mode & 0o777, 0o600)
})

test('the token for the control API comes from config, env or --token', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-tok-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))

  const fromConfig = join(dir, 'a.sock')
  const homeA = makeHome(t, `control: unix:${fromConfig}\ncontrolToken: cfg-token\n`)
  await startClient(t, { home: homeA }).ready
  assert.strictEqual((await call(fromConfig, 'GET', '/api/status')).status, 401)
  assert.strictEqual((await call(fromConfig, 'GET', '/api/status', undefined, { authorization: 'Bearer wrong' })).status, 401)
  const ok = await call(fromConfig, 'GET', '/api/status', undefined, { authorization: 'Bearer cfg-token' })
  assert.strictEqual(ok.status, 200)

  const fromEnv = join(dir, 'b.sock')
  const homeB = makeHome(t, `control: unix:${fromEnv}\ncontrolToken: cfg-token\n`)
  await startClient(t, { home: homeB, env: { CDSHNC_CTL_TOKEN: 'env-token' } }).ready
  assert.strictEqual((await call(fromEnv, 'GET', '/api/status')).status, 401)
  assert.strictEqual((await call(fromEnv, 'GET', '/api/status', undefined, { authorization: 'Bearer env-token' })).status, 200)

  const fromArg = join(dir, 'c.sock')
  const homeC = makeHome(t, `control: unix:${fromArg}\n`)
  await startClient(t, { home: homeC, args: ['--token', 'arg-token'] }).ready
  assert.strictEqual((await call(fromArg, 'GET', '/api/status')).status, 401)
  assert.strictEqual((await call(fromArg, 'GET', '/api/status', undefined, { authorization: 'Bearer arg-token' })).status, 200)
})

test('--listen overrides the config and --config names another file', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-ovr-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const cfgSock = join(dir, 'cfg.sock')
  const argSock = join(dir, 'arg.sock')
  const home = makeHome(t, '')
  const alt = join(dir, 'other.yaml')
  writeFileSync(alt, `server: https://x.example/dsh-nodes\ncontrol: unix:${cfgSock}\n`)

  const { ready } = startClient(t, { home, args: ['--config', alt, '--listen', `unix:${argSock}`] })
  assert.strictEqual(await ready, `listening unix:${argSock}`)
  const res = await call(argSock, 'GET', '/api/status')
  assert.strictEqual(res.json.server, 'https://x.example/dsh-nodes')
  assert.strictEqual(res.json.listen, `unix:${argSock}`)
})

test('the old url → token credentials shape is still read', async (t) => {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-old-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const sock = join(dir, 'ctl.sock')
  const home = makeHome(t,
    `server: https://dsh.example/dsh-nodes\ncontrol: unix:${sock}\n`,
    'https://dsh.example/dsh-nodes: old-token\nclient_nonce: abc\n')
  await startClient(t, { home }).ready
  const res = await call(sock, 'GET', '/api/status')
  assert.strictEqual(res.json.hasToken, true)
})

test('--help and --version work without starting a server', async (t) => {
  for (const [args, expectCode, needle] of [
    [['--version'], 0, /\d+\.\d+\.\d+/],
    [['--help'], 0, /--listen/],
    [['--bogus'], 2, /invalid option/],
  ]) {
    const child = spawn(BIN, args, { stdio: ['ignore', 'pipe', 'pipe'] })
    const [code, out, err] = await new Promise((resolve) => {
      let o = ''
      let e = ''
      child.stdout.on('data', (c) => { o += c })
      child.stderr.on('data', (c) => { e += c })
      child.on('exit', (c) => resolve([c, o, e]))
    })
    assert.strictEqual(code, expectCode, `${args.join(' ')}: ${err}`)
    assert.match(out + err, needle)
  }
})
