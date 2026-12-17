// The connect command: a pairing link exchanged for a token, and the enrollment
// flow waiting for approval — both written into the same config the JS client uses.
import test from 'node:test'
import assert from 'node:assert'
import { spawn } from 'node:child_process'
import http from 'node:http'
import { mkdtempSync, rmSync, readFileSync, writeFileSync, existsSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const BIN = process.env.CDSHNC_BIN || join(process.cwd(), 'build', 'c-dshnc')

function fakeServer (t, handlers) {
  const requests = []
  const server = http.createServer((req, res) => {
    const chunks = []
    req.on('data', (c) => chunks.push(c))
    req.on('end', () => {
      const text = Buffer.concat(chunks).toString('utf8')
      let body = null
      try { body = JSON.parse(text) } catch {}
      const url = new URL(req.url, 'http://x')
      requests.push({ method: req.method, path: url.pathname, query: Object.fromEntries(url.searchParams), headers: req.headers, body })
      const answer = handlers.find((h) => h.match(req.method, url.pathname))
      if (!answer) {
        res.writeHead(404, { 'content-type': 'application/json' })
        res.end(JSON.stringify({ code: 'bad_request', message: 'no route' }))
        return
      }
      const { status, obj } = answer.respond({ req, path: url.pathname, query: url.searchParams, body })
      const text2 = JSON.stringify(obj)
      res.writeHead(status, { 'content-type': 'application/json', 'content-length': Buffer.byteLength(text2) })
      res.end(text2)
    })
  })
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      const port = server.address().port
      t.after(() => server.close())
      resolve({ requests, base: `http://127.0.0.1:${port}/dsh-nodes`, port })
    })
  })
}

function run (args, home, timeoutMs = 8000) {
  return new Promise((resolve) => {
    const child = spawn(BIN, args, { env: { ...process.env, DSHNC_HOME: home }, stdio: ['ignore', 'pipe', 'pipe'] })
    let out = ''
    let err = ''
    child.stdout.on('data', (c) => { out += c })
    child.stderr.on('data', (c) => { err += c })
    const timer = setTimeout(() => child.kill('SIGKILL'), timeoutMs)
    child.on('exit', (code) => {
      clearTimeout(timer)
      resolve({ code, out, err })
    })
  })
}

function makeHome (t) {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-connect-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  return dir
}

test('a pairing link turns into a token and a server in the config', async (t) => {
  const fake = await fakeServer(t, [
    {
      match: (m, p) => m === 'POST' && p === '/dsh-nodes/v1/pair',
      respond: ({ body }) => ({
        status: 200,
        obj: { node: 9, name: 'nbw', alias: 'nbw', token: 'tok-pair-' + body.code },
      }),
    },
  ])
  const home = makeHome(t)
  const res = await run(['connect', `${fake.base}/pair?v=CODE123`], home)
  assert.strictEqual(res.code, 0, res.err)
  assert.match(res.out, /paired: node=9 alias=nbw/)

  const pair = fake.requests.find((r) => r.path === '/dsh-nodes/v1/pair')
  assert.strictEqual(pair.body.code, 'CODE123')
  assert.ok(pair.body.uuid.length >= 8)

  const config = readFileSync(join(home, 'config.yaml'), 'utf8')
  assert.match(config, new RegExp(`server: "${fake.base.replace(/[.]/g, '\\.')}"`))
  assert.match(config, /id: "[0-9a-f]{32}"/)
  const creds = readFileSync(join(home, 'credentials.yaml'), 'utf8')
  assert.match(creds, /token: "tok-pair-CODE123"/)
  assert.match(creds, new RegExp(fake.base.replace(/[.]/g, '\\.')))
})

test('enrollment waits for approval and stores the token it gets', async (t) => {
  let approved = false
  const fake = await fakeServer(t, [
    {
      match: (m, p) => m === 'POST' && p === '/dsh-nodes/v1/enroll',
      respond: () => { approved = true; return { status: 202, obj: { status: 'pending' } } },
    },
    {
      match: (m, p) => m === 'GET' && p.startsWith('/dsh-nodes/v1/enroll/'),
      respond: ({ query }) => {
        if (!approved) return { status: 202, obj: { status: 'pending' } }
        return { status: 200, obj: { status: 'approved', token: 'tok-enroll-' + query.get('nonce').slice(0, 6), node: 10, alias: 'nbw2' } }
      },
    },
  ])
  const home = makeHome(t)
  const res = await run(['connect', fake.base], home)
  assert.strictEqual(res.code, 0, res.err)
  assert.match(res.out, /enrollment requested/)
  assert.match(res.out, /approved: server=/)

  const enroll = fake.requests.find((r) => r.path === '/dsh-nodes/v1/enroll')
  assert.ok(enroll.body.uuid.length >= 8)
  assert.ok(enroll.body.nonce.length >= 16)
  const poll = fake.requests.find((r) => r.method === 'GET')
  assert.strictEqual(poll.query.nonce, enroll.body.nonce)

  const creds = readFileSync(join(home, 'credentials.yaml'), 'utf8')
  assert.match(creds, /token: "tok-enroll-[0-9a-f]{6}"/)
  const config = readFileSync(join(home, 'config.yaml'), 'utf8')
  assert.match(config, /server: /)
})

test('a stale pairing code is reported and nothing is written', async (t) => {
  const fake = await fakeServer(t, [
    {
      match: (m, p) => m === 'POST' && p === '/dsh-nodes/v1/pair',
      respond: () => ({ status: 404, obj: { code: 'bad_request', message: 'код не подходит' } }),
    },
  ])
  const home = makeHome(t)
  const res = await run(['connect', `${fake.base}/pair?v=NOPE`], home)
  assert.notStrictEqual(res.code, 0)
  assert.match(res.err, /pair: HTTP 404: код не подходит/)
  assert.strictEqual(existsSync(join(home, 'credentials.yaml')), false)
})
