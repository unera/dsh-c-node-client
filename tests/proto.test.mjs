// The protocol against a fake dsh-nodes server: a real HTTP server and a real
// WebSocket server (node:http + ws), and the client driven only through its
// own control socket and its own network traffic.
import test from 'node:test'
import assert from 'node:assert'
import { spawn } from 'node:child_process'
import http from 'node:http'
import { WebSocketServer } from 'ws'
import { mkdtempSync, rmSync, writeFileSync, readFileSync, existsSync, mkdirSync, statSync } from 'node:fs'
import { createHash } from 'node:crypto'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const BIN = process.env.CDSHNC_BIN || join(process.cwd(), 'build', 'c-dshnc')

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms))

async function waitFor (fn, what, timeout = 5000) {
  const until = Date.now() + timeout
  for (;;) {
    const v = await fn()
    if (v) return v
    if (Date.now() > until) throw new Error(`timed out waiting for ${what}`)
    await sleep(10)
  }
}

class FakeNode {
  constructor ({ token = 'node-token', epoch = 5, nodeId = 7 } = {}) {
    this.token = token
    this.epoch = epoch
    this.nodeId = nodeId
    this.maxCommandno = 0
    this.requests = []
    this.frames = []
    this.connections = 0
    this.queue = []
    this.autoPong = true
    this.announceEpochMismatch = false
    this.resultWaiters = new Map()
    this.uploadWaiters = new Map()
    this.downloads = new Map()
    this.ws = null
  }

  async start (t) {
    this.server = http.createServer((req, res) => {
      const chunks = []
      req.on('data', (c) => chunks.push(c))
      req.on('end', () => this.route(req, res, Buffer.concat(chunks)))
    })
    this.wss = new WebSocketServer({ noServer: true })
    this.server.on('upgrade', (req, socket, head) => {
      const proto = req.headers['sec-websocket-protocol']
      if (proto !== this.token) {
        this.upgradeRejected = proto
        socket.write('HTTP/1.1 401 Unauthorized\r\nconnection: close\r\ncontent-length: 0\r\n\r\n')
        socket.destroy()
        return
      }
      this.wss.handleUpgrade(req, socket, head, (ws) => {
        this.connections += 1
        this.ws = ws
        ws.on('message', (data) => {
          const frame = JSON.parse(data.toString('utf8'))
          this.frames.push(frame)
          if (frame.t === 'ping' && this.autoPong) {
            ws.send(JSON.stringify({ t: 'pong', no: frame.no }))
          }
        })
      })
    })
    await new Promise((resolve) => this.server.listen(0, '127.0.0.1', resolve))
    this.port = this.server.address().port
    this.base = `http://127.0.0.1:${this.port}/dsh-nodes`
    t.after(() => {
      for (const ws of this.wss.clients) ws.terminate()
      this.wss.close()
      this.server.close()
    })
    return this
  }

  route (req, res, raw) {
    const url = new URL(req.url, 'http://x')
    const text = raw.toString('utf8')
    const entry = { method: req.method, path: url.pathname, query: Object.fromEntries(url.searchParams), headers: req.headers, body: null, raw }
    if (text) { try { entry.body = JSON.parse(text) } catch { entry.body = text } }
    this.requests.push(entry)
    const json = (code, obj) => {
      const text = JSON.stringify(obj)
      res.writeHead(code, { 'content-type': 'application/json', 'content-length': Buffer.byteLength(text) })
      res.end(text)
    }
    // public enrollment routes (no bearer token yet)
    if (url.pathname === '/dsh-nodes/v1/enroll' && req.method === 'POST') {
      this.enrollPosts = (this.enrollPosts ?? 0) + 1
      return json(202, { status: 'pending', uuid: entry.body?.uuid })
    }
    const enrollPoll = /^\/dsh-nodes\/v1\/enroll\/([^/]+)$/.exec(url.pathname)
    if (enrollPoll && req.method === 'GET') {
      this.enrollPolls = (this.enrollPolls ?? 0) + 1
      if (this.enrollPolls >= (this.enrollApproveAfter ?? 1)) {
        return json(200, { status: 'approved', token: this.token, node: this.nodeId, alias: 'test' })
      }
      return json(202, { status: 'pending' })
    }
    // every node route needs the bearer token — a fake that skips this hides a client bug
    if (url.pathname.startsWith('/dsh-nodes/v1/') && entry.headers.authorization !== `Bearer ${this.token}`) {
      return json(401, { code: 'unauthorized', message: 'no node token' })
    }
    if (req.method === 'PUT' && url.pathname === '/dsh-nodes/v1/announce') {
      if (this.clientEpoch != null && typeof entry.body?.client_epoch === 'number' &&
          entry.body.client_epoch < this.clientEpoch) {
        return json(409, {
          code: 'client-epoch-stale',
          message: `поколение клиента ${entry.body.client_epoch} старше известного ${this.clientEpoch}: это старый экземпляр узла`,
          ...(this.noEpochHint ? {} : { client_epoch: this.clientEpoch }),
        })
      }
      if (this.announceEpochMismatch) {
        this.announceEpochMismatch = false
        return json(409, { code: 'epoch-mismatch', message: 'stale epoch' })
      }
      const announced = Array.isArray(entry.body?.apis) ? entry.body.apis : []
      this.apis = announced.map((a, i) => ({ id: i + 1, name: a.name, version: a.version }))
      return json(200, {
        node: this.nodeId,
        apis: this.apis,
        warnings: [],
        epoch: this.epoch,
        max_commandno: this.maxCommandno,
      })
    }
    if (req.method === 'GET' && url.pathname === '/dsh-nodes/v1/commands') {
      if (this.brokenFetchOnce) {
        this.brokenFetchOnce = false
        res.writeHead(200, { 'content-type': 'application/json', 'content-length': 7 })
        res.end('{broken')
        return
      }
      if (this.fetchEpochMismatch) {
        this.fetchEpochMismatch = false
        return json(409, { code: 'epoch-mismatch', message: 'stale epoch' })
      }
      const commands = []
      const limit = Number(url.searchParams.get('limit') || 0) || 1
      while (commands.length < limit && this.queue.length) {
        const cmd = this.queue.shift()
        commands.push(cmd)
        if (cmd.seq > this.maxCommandno) this.maxCommandno = cmd.seq
      }
      return json(200, { commands, ready: this.queue.length, epoch: this.epoch, max_commandno: this.maxCommandno })
    }
    if (req.method === 'POST' && url.pathname === '/dsh-nodes/v1/events') {
      if (this.eventsDisabled) return json(403, { code: 'events_disabled', message: 'events are off for this node' })
      return json(202, { accepted: true, device: 'ai' })
    }
    if (url.pathname === '/dsh-nodes/v1/naming') {
      if (req.method === 'GET') return json(200, { node: this.nodeId, name: 'ai', aliases: ['Хост для Кеши'] })
      if (req.method === 'PUT') {
        const body = entry.body ?? {}
        return json(200, { node: this.nodeId, name: body.name ?? 'ai', aliases: body.aliases ?? [], rejected: [] })
      }
    }
    if (req.method === 'POST' && url.pathname === '/dsh-nodes/v1/upload-file') {
      const seq = Number(url.searchParams.get('seq'))
      const waiter = this.uploadWaiters.get(seq)
      if (waiter) { this.uploadWaiters.delete(seq); waiter(entry) }
      return json(200, { ok: true, bytes: entry.raw.length })
    }
    if (req.method === 'POST' && url.pathname === '/dsh-nodes/v1/download-file') {
      const seq = Number(url.searchParams.get('seq'))
      const file = this.downloads.get(seq)
      if (!file) return json(404, { code: 'bad_request', message: 'no such transfer' })
      const buf = Buffer.from(file.content)
      const headers = { 'content-type': 'application/octet-stream', 'content-length': buf.length }
      if (file.sha256 !== null) headers['x-sha256'] = file.sha256
      res.writeHead(200, headers)
      res.end(buf)
      return
    }
    const m = /^\/dsh-nodes\/v1\/commands\/(\d+)\/result$/.exec(url.pathname)
    if (req.method === 'POST' && m) {
      const seq = Number(m[1])
      const waiter = this.resultWaiters.get(seq)
      if (waiter) { this.resultWaiters.delete(seq); waiter(entry.body) }
      return json(200, { seq, ok: Boolean(entry.body?.ok) })
    }
    return json(404, { code: 'not_found', message: url.pathname })
  }

  apiId (name) {
    const a = (this.apis ?? []).find((x) => x.name === name)
    if (!a) throw new Error(`api ${name} was not announced`)
    return a.id
  }

  waitUpload (seq, timeout = 5000) {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`no upload for command ${seq}`)), timeout)
      this.uploadWaiters.set(seq, (entry) => { clearTimeout(timer); resolve(entry) })
    })
  }

  pushState (ws = this.ws) {
    if (!ws || ws.readyState !== 1) return
    ws.send(JSON.stringify({ t: 'state', epoch: this.epoch, max_commandno: this.maxCommandno }))
  }

  waitResult (seq, timeout = 5000) {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error(`no result for command ${seq}`)), timeout)
      this.resultWaiters.set(seq, (body) => { clearTimeout(timer); resolve(body) })
    })
  }
}

function makeHome (t, fake, extra = {}) {
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-proto-'))
  const sock = join(dir, 'ctl.sock')
  const merged = { max: 'full', base: 'full', ...extra }
  const lines = [
    `server: ${fake.base}`,
    `control: unix:${sock}`,
    ...Object.entries(merged).map(([k, v]) => `${k}: ${v}`),
  ]
  writeFileSync(join(dir, 'config.yaml'), lines.join('\n') + '\n')
  writeFileSync(join(dir, 'credentials.yaml'), `servers:\n  - url: ${fake.base}\n    token: ${fake.token}\n`)
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  return { dir, sock }
}

function startClient (t, home) {
  const child = spawn(BIN, [], {
    stdio: ['ignore', 'pipe', 'pipe'],
    env: { ...process.env, DSHNC_HOME: home.dir, CDSHNC_LOG: 'normal' },
  })
  child.stderr.on('data', () => {})
  const ready = new Promise((resolve, reject) => {
    let out = ''
    child.stdout.on('data', (chunk) => {
      out += chunk
      if (out.includes('listening')) resolve(out.trim().split('\n')[0])
    })
    child.on('exit', (code) => reject(new Error(`client exited early (${code})`)))
  })
  t.after(() => child.kill('SIGTERM'))
  return { child, ready }
}

function ctl (sock, method, path, body) {
  return new Promise((resolve, reject) => {
    const payload = body === undefined ? null : Buffer.from(JSON.stringify(body))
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
        resolve({ status: res.statusCode, json: JSON.parse(text) })
      })
    })
    req.on('error', reject)
    if (payload) req.write(payload)
    req.end()
  })
}

const status = async (sock) => (await ctl(sock, 'GET', '/api/status')).json

test('announce, websocket and an empty fetch: the loop sleeps on state frames', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready

  const announce = await waitFor(() => fake.requests.find((r) => r.path === '/dsh-nodes/v1/announce'), 'announce')
  assert.strictEqual(announce.method, 'PUT')
  assert.strictEqual(announce.headers.authorization, 'Bearer node-token')
  assert.strictEqual(announce.body.epoch, null)
  assert.ok(announce.body.client_epoch >= 1)
  assert.strictEqual(announce.body.apis[0].name, 'shell')
  assert.strictEqual(announce.body.apis[0].methods[0].method, 'exec')

  await waitFor(() => fake.connections >= 1, 'websocket connection')
  assert.strictEqual(fake.upgradeRejected, undefined, 'the token must come as a subprotocol')

  const state = await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'client state frame')
  assert.strictEqual(state.epoch, 5)
  assert.strictEqual(state.client_epoch, announce.body.client_epoch)
  assert.strictEqual(state.max_commandno, 0)

  const fetch = await waitFor(() => fake.requests.find((r) => r.path === '/dsh-nodes/v1/commands'), 'commands fetch')
  assert.strictEqual(fetch.method, 'GET')
  assert.strictEqual(fetch.query.epoch, '5')
  assert.strictEqual(fetch.query.client_epoch, String(announce.body.client_epoch))
  assert.strictEqual(fetch.query.limit, '5')

  // empty batch: a state frame again, and no polling
  await waitFor(() => fake.frames.filter((f) => f.t === 'state').length >= 2, 'second state frame')
  const requestsBefore = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
  await sleep(300)
  const requestsAfter = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
  assert.strictEqual(requestsAfter, requestsBefore, 'the client must not poll')

  const st = await status(home.sock)
  assert.strictEqual(st.epoch, 5)
  assert.strictEqual(st.clientEpoch, announce.body.client_epoch)
  assert.strictEqual(st.maxCommandNo, 0)
  assert.strictEqual(st.wsConnected, true)
  assert.strictEqual(st.announced, true)
  assert.strictEqual(st.nodeId, 7)
})

test('max_commandno is adopted from the state frame and from the fetch answer', async (t) => {
  const fake = await new FakeNode().start(t)
  fake.maxCommandno = 41
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  // the server names a number the client never saw: a hole in the numbering
  fake.maxCommandno = 42
  fake.pushState()
  await waitFor(() => fake.frames.find((f) => f.t === 'state' && f.max_commandno === 42), 'state with adopted 42')

  const fetch = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').at(-1)
  assert.strictEqual(fetch.query.max_commandno, '42')
  assert.strictEqual((await status(home.sock)).maxCommandNo, 42)
})

test('a command is fetched, executed, reported and closed', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const resultPromise = fake.waitResult(43)
  fake.queue.push({
    seq: 43,
    api: 1,
    method: 'exec',
    args: { command: 'printf hello' },
    timeout: 10,
    sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 43
  fake.pushState()

  const result = await resultPromise
  assert.strictEqual(result.ok, true)
  assert.ok(Array.isArray(result.results) && result.results.length >= 2)
  assert.strictEqual(result.results[0].text, 'hello')
  const report = JSON.parse(result.results.at(-1).text)
  assert.strictEqual(report.code, 0)

  // after the result the client says state with the number it accepted
  await waitFor(() => fake.frames.some((f) => f.t === 'state' && f.max_commandno === 43), 'state with 43')
  const st = await status(home.sock)
  assert.strictEqual(st.maxCommandNo, 43)

  // and fetches again until the batch is empty
  const fetches = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands')
  assert.ok(fetches.length >= 2)
})

test('a sandboxed command runs under bwrap: ro reads, rw writes only inside the roots', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-sb-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  // rw: writing inside the root works, writing outside does not
  const r1 = fake.waitResult(44)
  fake.queue.push({
    seq: 44, api: 1, method: 'exec',
    args: { command: `printf inside > ${dir}/w.txt && cat ${dir}/w.txt && (touch /etc/cdshnc-sb-test && echo wrote-etc || echo denied-etc)` },
    timeout: 10, sandbox: { mode: 'rw' },
  })
  fake.maxCommandno = 44
  fake.pushState()
  const res1 = await r1
  assert.strictEqual(res1.ok, true)
  assert.match(res1.results[0].text, /^insidedenied-etc/)
  assert.ok(res1.results[1].text.startsWith('[stderr] ') && res1.results[1].text.length > 12)
  const report = JSON.parse(res1.results.at(-1).text)
  assert.strictEqual(report.sandbox.mode, 'rw')
  assert.strictEqual(report.sandbox.enforcement, 'bwrap')
  assert.strictEqual(report.sandbox.denied, undefined)
  assert.strictEqual(report.sandbox.runnerFailure, false)

  // ro: even the root is read-only
  const r2 = fake.waitResult(45)
  fake.queue.push({
    seq: 45, api: 1, method: 'exec',
    args: { command: `(touch ${dir}/no 2>/dev/null && echo wrote || echo denied)` },
    timeout: 10, sandbox: { mode: 'ro' },
  })
  fake.maxCommandno = 45
  fake.pushState()
  const res2 = await r2
  assert.strictEqual(res2.results[0].text, 'denied\n')
})

test('4409 closes the socket and the client re-announces with epoch null', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const firstAnnounce = fake.requests.find((r) => r.path === '/dsh-nodes/v1/announce')

  fake.epoch = 6
  fake.ws.close(4409, 'epoch')

  const second = await waitFor(
    () => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce')[1],
    're-announce', 5000,
  )
  assert.strictEqual(second.body.epoch, null)
  assert.ok(second.body.client_epoch > firstAnnounce.body.client_epoch)
  await waitFor(() => fake.frames.find((f) => f.t === 'state' && f.epoch === 6), 'state with epoch 6')
})

test('409 epoch-mismatch on the fetch resets the generation and re-announces', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  fake.fetchEpochMismatch = true
  const { ready } = startClient(t, home)
  await ready

  const second = await waitFor(
    () => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce')[1],
    're-announce after 409', 5000,
  )
  assert.strictEqual(second.body.epoch, null)
  assert.ok(second.body.client_epoch >= 2)
})

test('ping is answered with pong and a missed pong reconnects the socket', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake, { pingInterval: 1 })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')

  const ping = await waitFor(() => fake.frames.find((f) => f.t === 'ping'), 'ping frame', 5000)
  assert.strictEqual(typeof ping.no, 'number')
  await sleep(300)
  assert.strictEqual((await status(home.sock)).wsConnected, true)

  // the server goes silent: no pong must be seen as a dead link
  const memBefore = (await status(home.sock)).mem
  fake.autoPong = false
  const pingsBefore = fake.frames.filter((f) => f.t === 'ping').length
  await waitFor(() => fake.frames.filter((f) => f.t === 'ping').length > pingsBefore, 'second ping', 5000)
  await waitFor(() => fake.connections >= 2, 'reconnect after missed pong', 8000)
  await sleep(200)
  const memAfter = (await status(home.sock)).mem
  assert.strictEqual(memAfter.blocks, memBefore.blocks, `ws reconnect allocated: ${JSON.stringify(memBefore)} → ${JSON.stringify(memAfter)}`)
  assert.strictEqual(memAfter.allocs, memBefore.allocs, `ws reconnect called our malloc: ${JSON.stringify(memBefore)} → ${JSON.stringify(memAfter)}`)
})

test('commands run in parallel up to maxConcurrent', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r1 = fake.waitResult(51)
  const r2 = fake.waitResult(52)
  fake.queue.push(
    { seq: 51, api: 1, method: 'exec', args: { command: 'sleep 0.3; printf first' }, timeout: 10, sandbox: { mode: 'full' } },
    { seq: 52, api: 1, method: 'exec', args: { command: 'sleep 0.3; printf second' }, timeout: 10, sandbox: { mode: 'full' } },
  )
  fake.maxCommandno = 52
  const started = Date.now()
  fake.pushState()

  const [a, b] = await Promise.all([r1, r2])
  const elapsed = Date.now() - started
  assert.strictEqual(a.results[0].text, 'first')
  assert.strictEqual(b.results[0].text, 'second')
  // one at a time would take 600 ms; two slots take ~300 ms
  assert.ok(elapsed < 550, `commands did not run in parallel: ${elapsed} ms`)

  const st = await status(home.sock)
  assert.strictEqual(st.maxConcurrent, 5)
  assert.strictEqual(st.commands.slots, 5)
})

test('a result that does not fit the arena is refused from static memory', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake, { arenaBytes: 131072 })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const resultPromise = fake.waitResult(61)
  fake.queue.push({
    seq: 61, api: 1, method: 'exec',
    args: { command: 'head -c 40000 /dev/zero | tr "\\0" x' },
    timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 61
  fake.pushState()

  const result = await resultPromise
  assert.strictEqual(result.ok, false)
  assert.strictEqual(result.code, 'internal')
  assert.match(result.message, /arena/)

  // the client is still alive and its own memory is unchanged
  const st = await status(home.sock)
  assert.strictEqual(st.arenaBytes, 131072)
  assert.strictEqual(st.commands.running, 0)
})

test('config limits reach the status: maxConcurrent, arenaBytes, controlSlots', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake, { maxConcurrent: 3, arenaBytes: 262144, controlSlots: 7 })
  const { ready } = startClient(t, home)
  await ready
  const st = await status(home.sock)
  assert.strictEqual(st.maxConcurrent, 3)
  assert.strictEqual(st.arenaBytes, 262144)
  assert.strictEqual(st.controlSlots, 7)
  assert.strictEqual(st.commands.slots, 3)
  const fetch = await waitFor(() => fake.requests.find((r) => r.path === '/dsh-nodes/v1/commands'), 'fetch')
  assert.strictEqual(fetch.query.limit, '3')
})

test('unicode output of a command arrives intact', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r = fake.waitResult(95)
  fake.queue.push({
    seq: 95, api: 1, method: 'exec',
    args: { command: "printf 'привет, мир! ёж — 😀'" }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 95
  fake.pushState()
  const res = await r
  assert.strictEqual(res.ok, true)
  assert.strictEqual(res.results[0].text, 'привет, мир! ёж — 😀')

  // a C locale must not turn the output into question marks: the client gives
  // the child a UTF-8 locale when the environment has none
  const r3 = fake.waitResult(97)
  fake.queue.push({
    seq: 97, api: 1, method: 'exec',
    args: { command: 'LC_ALL=C printf "ascii-only-check" ; printf "%s" "привет" | wc -c' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 97
  fake.pushState()
  const res3 = await r3
  assert.strictEqual(res3.results[0].text, 'ascii-only-check12\n')

  // and the command receives unicode arguments as typed
  const r2 = fake.waitResult(96)
  fake.queue.push({
    seq: 96, api: 1, method: 'exec',
    args: { command: 'printf "%s" "тест-аргумент"' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 96
  fake.pushState()
  const res2 = await r2
  assert.strictEqual(res2.results[0].text, 'тест-аргумент')
})

test('malformed frames and a broken server answer do not kill the loop', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const brokenFrames = [
    '',
    '{',
    'null',
    '[]',
    '"a string"',
    '{bad',
    '{"t":"state","epoch":"x"',
    '{"t":123}',
    '{"t":"state","epoch":"5","max_commandno":"x"}',
    '{"t":"unknown"}',
    '{"t":"pong","no":"not-a-number"}',
    '{"t":"state","epoch":' + '['.repeat(80) + ']'.repeat(80) + '}',
    '{"t":"state","epoch":5,"max_commandno":1e999}',
  ]
  for (const frame of brokenFrames) fake.ws.send(frame)

  // a valid frame still wakes the client: the loop survived all of the above
  const fetchesBefore = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
  fake.pushState()
  await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length > fetchesBefore, 'fetch after garbage')
  const st = await status(home.sock)
  assert.strictEqual(st.wsConnected, true)

  // a broken HTTP answer is retried, not fatal
  fake.brokenFetchOnce = true
  const f2 = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
  fake.pushState()
  await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length > f2, 'broken fetch')
  await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length >= f2 + 2, 'retry after broken answer', 4000)

  // and a normal command still runs after all that
  const r = fake.waitResult(98)
  fake.queue.push({
    seq: 98, api: 1, method: 'exec',
    args: { command: 'printf alive' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 98
  fake.pushState()
  const res = await r
  assert.strictEqual(res.results[0].text, 'alive')
})

test('own memory does not grow over repeated exchanges', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const cycles = async (n) => {
    for (let i = 0; i < n; i++) {
      const fetches = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
      fake.pushState()
      await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length > fetches, `fetch ${i}`)
    }
    await sleep(100)
    return (await status(home.sock)).mem
  }

  // the first round pays for one-time growth (buffers reaching their size), the
  // second one must not move at all
  await cycles(10)
  const steady = await cycles(25)
  const after = await cycles(25)
  assert.strictEqual(after.blocks, steady.blocks, `blocks grew: ${JSON.stringify(steady)} → ${JSON.stringify(after)}`)
  assert.strictEqual(after.bytes, steady.bytes, `bytes grew: ${JSON.stringify(steady)} → ${JSON.stringify(after)}`)
  assert.strictEqual(after.allocs, steady.allocs, `own malloc happened at runtime: ${JSON.stringify(steady)} → ${JSON.stringify(after)}`)
})

test('SIGINT waits for the running command and no new commands are taken', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { child, ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const resultPromise = fake.waitResult(71)
  fake.queue.push({
    seq: 71, api: 1, method: 'exec',
    args: { command: 'sleep 0.4; printf done' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 71
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'command running')

  const fetchesBefore = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length
  const exited = new Promise((resolve) => child.on('exit', (code) => resolve(code)))
  const signalledAt = Date.now()
  child.kill('SIGINT')
  await sleep(100)
  // the server pushes state while the client drains: it must not fetch
  fake.pushState()
  await sleep(150)
  assert.strictEqual(fake.requests.filter((r) => r.path === '/dsh-nodes/v1/commands').length, fetchesBefore)

  const result = await resultPromise
  assert.strictEqual(result.results[0].text, 'done')
  const code = await exited
  assert.strictEqual(code, 0)
  const elapsed = Date.now() - signalledAt
  assert.ok(elapsed >= 350 && elapsed < 1500, `unexpected drain time ${elapsed} ms`)
})

test('SIGTERM drain timeout comes from the config (signals.term.timeout)', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake, { signals: '\n  int:\n    timeout: 5.0\n  term:\n    timeout: 0.2' })
  const { child, ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const st = await status(home.sock)
  assert.strictEqual(st.signals.term, 0.2)
  assert.strictEqual(st.signals.int, 5.0)

  fake.queue.push({
    seq: 72, api: 1, method: 'exec',
    args: { command: 'sleep 5' }, timeout: 20, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 72
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'command running')

  const exited = new Promise((resolve) => child.on('exit', (code) => resolve(code)))
  const signalledAt = Date.now()
  child.kill('SIGTERM')
  const code = await exited
  const elapsed = Date.now() - signalledAt
  assert.strictEqual(code, 0)
  assert.ok(elapsed < 1200, `SIGTERM took too long: ${elapsed} ms`)
})

test('SIGHUP waits for the running command, then re-executes itself with the same pid', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { child, ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const pidBefore = (await status(home.sock)).pid
  const announcesBefore = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce').length

  const resultPromise = fake.waitResult(73)
  fake.queue.push({
    seq: 73, api: 1, method: 'exec',
    args: { command: 'sleep 0.3; printf before-hup' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 73
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'command running')

  child.kill('SIGHUP')
  const result = await resultPromise
  assert.strictEqual(result.results[0].text, 'before-hup')

  // the new image announces again, with the same pid
  await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce').length > announcesBefore, 're-announce after HUP', 5000)
  const st = await status(home.sock)
  assert.strictEqual(st.pid, pidBefore)
  await waitFor(() => fake.connections >= 2, 'new websocket after HUP', 5000)
})

test('the control API restart method drains and re-executes with the same pid', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const pidBefore = (await status(home.sock)).pid
  const announcesBefore = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce').length

  const resultPromise = fake.waitResult(74)
  fake.queue.push({
    seq: 74, api: 1, method: 'exec',
    args: { command: 'sleep 0.3; printf via-restart' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 74
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'command running')

  const res = await ctl(home.sock, 'POST', '/rpc', { id: 1, method: 'restart' })
  assert.strictEqual(res.status, 200)
  assert.deepStrictEqual(res.json.result, { ok: true, draining: true })

  // while the drain is still going, a second restart is refused
  const again = await ctl(home.sock, 'POST', '/rpc', { id: 2, method: 'restart' })
  assert.match(again.json.error.message, /draining/)

  const result = await resultPromise
  assert.strictEqual(result.results[0].text, 'via-restart')

  await waitFor(() => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce').length > announcesBefore, 're-announce after restart', 5000)
  const st = await status(home.sock)
  assert.strictEqual(st.pid, pidBefore)
})

test('stdin is fed to the command and stderr is marked', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r1 = fake.waitResult(81)
  fake.queue.push({
    seq: 81, api: 1, method: 'exec',
    args: { command: 'cat', stdin: 'hello stdin' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 81
  fake.pushState()
  const res = await r1
  assert.strictEqual(res.ok, true)
  assert.strictEqual(res.results[0].text, 'hello stdin')

  const r2 = fake.waitResult(82)
  fake.queue.push({
    seq: 82, api: 1, method: 'exec',
    args: { command: 'echo oops >&2; exit 3' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 82
  fake.pushState()
  const res2 = await r2
  assert.strictEqual(res2.ok, true)
  assert.ok(res2.results[0].text.startsWith('[stderr] '))
  assert.match(res2.results[0].text, /oops/)
  const report = JSON.parse(res2.results.at(-1).text)
  assert.strictEqual(report.code, 3)
  assert.strictEqual(typeof report.cwd, 'string')
})

test('large output is clipped with a marker showing the real size', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r = fake.waitResult(83)
  fake.queue.push({
    seq: 83, api: 1, method: 'exec',
    args: { command: 'head -c 60000 /dev/zero | tr "\\\\0" x' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 83
  fake.pushState()
  const res = await r
  assert.strictEqual(res.ok, true)
  assert.match(res.results[0].text, /truncated: showing \d+ of 60000 bytes/)
})

test('a cancel command kills the running process', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const victim = fake.waitResult(85)
  const killer = fake.waitResult(86)
  fake.queue.push({
    seq: 85, api: 1, method: 'exec',
    args: { command: 'sleep 5' }, timeout: 20, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 85
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'sleep running')

  fake.queue.push({
    seq: 86, api: -1, method: '#INTERNAL.CANCEL', args: { seq: 85 }, timeout: 10,
  })
  fake.maxCommandno = 86
  fake.pushState()

  const rv = await victim
  assert.strictEqual(rv.ok, false)
  assert.strictEqual(rv.code, 'cancelled')
  const rk = await killer
  assert.strictEqual(rk.ok, true)
  assert.match(rk.results[0].text, /"cancelled":true/)
})

test('client_epoch survives a restart of the client', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const first = startClient(t, home)
  await first.ready
  const a1 = await waitFor(() => fake.requests.find((r) => r.path === '/dsh-nodes/v1/announce'), 'first announce')
  assert.strictEqual(a1.body.client_epoch, 1)
  first.child.kill('SIGTERM')
  await new Promise((resolve) => first.child.on('exit', resolve))

  const second = startClient(t, home)
  await second.ready
  const a2 = await waitFor(
    () => fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce')[1],
    'second announce', 5000,
  )
  assert.strictEqual(a2.body.client_epoch, 2)
})

test('FLUSH is a barrier: it answers only after the running commands finish', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const work = fake.waitResult(91)
  const barrier = fake.waitResult(92)
  const order = []
  work.then(() => order.push('work'))
  barrier.then(() => order.push('flush'))
  fake.queue.push(
    { seq: 91, api: 1, method: 'exec', args: { command: 'sleep 0.4; printf worked' }, timeout: 10, sandbox: { mode: 'full' } },
    { seq: 92, api: -1, method: '#INTERNAL.FLUSH', args: {}, timeout: 10 },
  )
  fake.maxCommandno = 92
  fake.pushState()

  const [rw, rb] = await Promise.all([work, barrier])
  assert.strictEqual(rw.results[0].text, 'worked')
  assert.strictEqual(rb.ok, true)
  assert.match(rb.results[0].text, /"flushed":true/)
  assert.deepStrictEqual(order, ['work', 'flush'])
})

test('a local approver asks the human and reports allow/deny', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-approve-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const dump = join(dir, 'dump.txt')
  const script = join(dir, 'ask.sh')
  writeFileSync(script, [
    '#!/bin/sh',
    `{ echo "arg=$1"; echo "mode=$DSHNC_APPROVAL_MODE"; echo "id=$DSHNC_APPROVAL_ID"; echo "session=$DSHNC_SESSION"; echo "question=$DSHNC_QUESTION"; echo "call=$DSHNC_CALL"; echo "for=$DSHNC_APPROVAL_FOR"; echo "about=$DSHNC_APPROVAL_ABOUT"; echo "stdin:"; cat; } > ${dump}`,
    'if [ "$DSHNC_APPROVAL_MODE" = "deny" ]; then exit 1; fi',
    'if [ "$DSHNC_APPROVAL_MODE" = "timeout" ]; then sleep 5; exit 0; fi',
    'exit 0',
    '',
  ].join('\n'))
  const home = makeHome(t, fake, {
    ask: `\n  local:\n    enabled: true\n    tool:\n      command: "/bin/sh ${script} %s"`,
  })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r = fake.waitResult(101)
  fake.queue.push({
    seq: 101, api: -1, method: '#INTERNAL.APPROVE', timeout: 5,
    args: { id: 'q1', mode: 'rw', text: 'позволить запись?', for: { node: 7, name: 'nbw' },
      hidden: { session: 'sess-1', sessionTitle: 'Тест', turn: '7', callId: 'call-1', node: { id: 7, name: 'nbw' }, mode: 'rw' } },
    session: 'sess-1', question: { rootCallId: 'root-1', callId: 'call-1' },
  })
  fake.maxCommandno = 101
  fake.pushState()
  const res = await r
  assert.strictEqual(res.ok, true)
  assert.strictEqual(res.code, 'approved')
  const verdict = JSON.parse(res.results[0].text)
  assert.strictEqual(verdict.approved, true)
  assert.strictEqual(verdict.outcome, 'allow')

  const seen = readFileSync(dump, 'utf8')
  assert.match(seen, /arg=позволить запись\?/)
  assert.match(seen, /mode=rw/)
  assert.match(seen, /id=q1/)
  assert.match(seen, /session=sess-1/)
  assert.match(seen, /question=root-1/)
  assert.match(seen, /call=call-1/)
  assert.match(seen, /for=7/)
  assert.match(seen, /about=self/)
  assert.match(seen, /"text":"позволить запись\?"/)
  assert.match(seen, /"hidden":\{"session":"sess-1","sessionTitle":"Тест","turn":"7"/)

  // a "no" from the human is an answer, not a failed command
  const r2 = fake.waitResult(102)
  fake.queue.push({
    seq: 102, api: -1, method: '#INTERNAL.APPROVE', timeout: 5,
    args: { id: 'q2', mode: 'deny', text: 'нельзя' },
  })
  fake.maxCommandno = 102
  fake.pushState()
  const res2 = await r2
  assert.strictEqual(res2.ok, true)
  assert.strictEqual(res2.code, 'deny')
  assert.strictEqual(JSON.parse(res2.results[0].text).approved, false)
})

test('without a configured approver the answer is honest and the command still ok', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r = fake.waitResult(103)
  fake.queue.push({
    seq: 103, api: -1, method: '#INTERNAL.APPROVE', timeout: 5,
    args: { id: 'q3', mode: 'rw', text: 'вопрос' },
  })
  fake.maxCommandno = 103
  fake.pushState()
  const res = await r
  assert.strictEqual(res.ok, false)
  assert.strictEqual(res.code, 'no_local_approver')
})

test('an approval dialogue can be cancelled by its seq', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-approve2-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const script = join(dir, 'slow.sh')
  writeFileSync(script, '#!/bin/sh\nsleep 5\nexit 0\n')
  const home = makeHome(t, fake, {
    ask: `\n  local:\n    enabled: true\n    tool:\n      command: "/bin/sh ${script} %s"`,
  })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const r = fake.waitResult(104)
  const killer = fake.waitResult(105)
  fake.queue.push({
    seq: 104, api: -1, method: '#INTERNAL.APPROVE', timeout: 30,
    args: { id: 'q4', mode: 'rw', text: 'долгий вопрос' },
  })
  fake.maxCommandno = 104
  fake.pushState()
  await waitFor(async () => (await status(home.sock)).commands.running === 1, 'dialogue running')

  fake.queue.push({ seq: 105, api: -1, method: '#INTERNAL.CANCEL', args: { seq: 104 }, timeout: 5 })
  fake.maxCommandno = 105
  fake.pushState()
  const res = await r
  assert.strictEqual(res.ok, true)
  assert.strictEqual(res.code, 'cancelled')
  assert.strictEqual(JSON.parse(res.results[0].text).outcome, 'cancelled')
  await killer
})


test('announce declares shell, session and files with own versions and rules', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  const announce = await waitFor(() => fake.requests.find((r) => r.path === '/dsh-nodes/v1/announce'), 'announce')
  const names = announce.body.apis.map((a) => a.name)
  assert.deepStrictEqual(names, ['shell', 'session', 'files', 'job'])
  const filesApi = announce.body.apis.find((a) => a.name === 'files')
  const fileMethods = filesApi.methods.map((m) => m.method)
  assert.ok(fileMethods.includes('copyToDevice') && fileMethods.includes('copyFromDevice'))
  for (const api of announce.body.apis) {
    assert.match(api.version, /^c-dshnc-\d+\.\d+\.\d+$/, `api ${api.name} has its own version`)
    assert.ok(Array.isArray(api.methods) && api.methods.length >= 1)
    for (const m of api.methods) assert.ok(m.args && typeof m.args === 'object')
  }
  const rules = announce.body.applyRules ?? []
  assert.ok(rules.some((r) => r.api === 'session' && r.method === 'chdir' && r.rule === 'flushAround'))
  assert.ok(rules.some((r) => r.api === 'session' && r.method === 'ping' && r.rule === 'timing'))
  assert.ok(announce.body.apis.some((a) => a.name === 'files' && a.methods.some((m) => m.method === 'edit')))
})

test('session: cwd, mkdir, chdir, id and ping', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-sess-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const sid = fake.apiId('session')

  const call = async (seq, method, extra = {}) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: sid, method, args: {}, timeout: 10, session: 'sess-1', ...extra })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  const id = await call(201, 'id')
  assert.strictEqual(id.ok, true)
  assert.deepStrictEqual(JSON.parse(id.results[0].text), { session: 'sess-1', node: 7 })

  const ping = await call(202, 'ping')
  const pj = JSON.parse(ping.results[0].text)
  assert.strictEqual(typeof pj.upSeconds, 'number')
  assert.strictEqual(pj.platform, 'linux')
  assert.strictEqual(typeof ping.now, 'number', 'the timing rule needs the node clock')

  const cwd = await call(203, 'cwd')
  assert.strictEqual(cwd.results[0].text, join(dir, 'sess-1'))

  const mk = await call(204, 'mkdir', { args: { path: join(dir, 'sess-1', 'sub') } })
  assert.strictEqual(mk.ok, true)
  assert.match(mk.results[0].text, / \(created\)$/)

  const ch = await call(205, 'chdir', { args: { path: join(dir, 'sess-1', 'sub') } })
  assert.strictEqual(ch.ok, true)
  assert.strictEqual(ch.results[0].text, join(dir, 'sess-1', 'sub'))
  const cwd2 = await call(206, 'cwd')
  assert.strictEqual(cwd2.results[0].text, join(dir, 'sess-1', 'sub'))

  // chdir outside the roots is refused
  const denied = await call(207, 'chdir', { args: { path: '/etc' } })
  assert.strictEqual(denied.ok, false)
  assert.strictEqual(denied.code, 'workdir_denied')

  // an exec of that session starts in its directory
  const r = fake.waitResult(208)
  fake.queue.push({
    seq: 208, api: fake.apiId('shell'), method: 'exec',
    args: { command: 'pwd' }, timeout: 10, session: 'sess-1', sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 208
  fake.pushState()
  const res = await r
  assert.strictEqual(res.results[0].text.trim(), join(dir, 'sess-1', 'sub'))
})

test('session errors are returned instead of running in a foreign directory', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-bad-sess-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const exec = fake.waitResult(931)
  fake.queue.push({
    seq: 931, api: fake.apiId('shell'), method: 'exec',
    args: { command: 'pwd' }, timeout: 10, session: '..', sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 931
  fake.pushState()
  const r1 = await exec
  assert.strictEqual(r1.ok, false)
  assert.strictEqual(r1.code, 'bad_session')

  const mk = fake.waitResult(932)
  fake.queue.push({
    seq: 932, api: fake.apiId('session'), method: 'mkdir',
    args: { path: join(dir, 'x') }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 932
  fake.pushState()
  const r2 = await mk
  assert.strictEqual(r2.ok, false)
  assert.strictEqual(r2.code, 'bad_session')
})

test('files: write, read, edit, list, stat and path denial', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-files-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const fid = fake.apiId('files')
  const file = join(dir, 'test.txt')

  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: fid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  const w = await call(301, 'write', { path: file, content: 'привет\n' })
  assert.strictEqual(w.ok, true, JSON.stringify(w))
  const wj = JSON.parse(w.results[0].text)
  assert.strictEqual(wj.path, file)
  assert.ok(wj.version)

  const r = await call(302, 'read', { path: file })
  const rj = JSON.parse(r.results[0].text)
  assert.strictEqual(rj.text, 'привет\n')
  assert.strictEqual(rj.size, Buffer.byteLength('привет\n'))
  assert.strictEqual(rj.truncated, false)

  // a stale version is refused
  const stale = await call(303, 'write', { path: file, content: 'x', ifVersion: '1-1' })
  assert.strictEqual(stale.ok, false)
  assert.strictEqual(stale.code, 'stale')

  const e = await call(304, 'edit', { path: file, old: 'привет', new: 'пока', ifVersion: rj.version })
  assert.strictEqual(e.ok, true)
  assert.strictEqual(JSON.parse(e.results[0].text).replaced, 1)

  const ambiguousFile = join(dir, 'dup.txt')
  await call(305, 'write', { path: ambiguousFile, content: 'a a' })
  const ambiguous = await call(306, 'edit', { path: ambiguousFile, old: 'a', new: 'b' })
  assert.strictEqual(ambiguous.ok, false)
  assert.strictEqual(ambiguous.code, 'ambiguous_edit')
  const all = await call(307, 'edit', { path: ambiguousFile, old: 'a', new: 'b', replaceAll: true })
  assert.strictEqual(JSON.parse(all.results[0].text).replaced, 2)

  const l = await call(308, 'list', { path: dir })
  const lj = JSON.parse(l.results[0].text)
  assert.ok(lj.entries.some((e) => e.name === 'test.txt' && e.type === 'file'))

  const s = await call(309, 'stat', { path: file })
  const sj = JSON.parse(s.results[0].text)
  assert.strictEqual(sj.exists, true)
  assert.strictEqual(typeof sj.version, 'string')
  const missing = await call(310, 'stat', { path: join(dir, 'nope') })
  assert.strictEqual(JSON.parse(missing.results[0].text).exists, false)

  const denied = await call(311, 'read', { path: '/etc/hostname' })
  assert.strictEqual(denied.ok, false)
  assert.strictEqual(denied.code, 'path_denied')

  // sha256 of the file matches node's crypto, including the utf-8 и конец строки
  const sha = await call(312, 'sha256', { path: file })
  const shaj = JSON.parse(sha.results[0].text)
  assert.strictEqual(shaj.sha256, createHash('sha256').update('пока\n').digest('hex'))
  assert.strictEqual(shaj.size, Buffer.byteLength('пока\n'))
  const empty = join(dir, 'empty.bin')
  await call(313, 'write', { path: empty, content: '' })
  const shaEmpty = await call(314, 'sha256', { path: empty })
  assert.strictEqual(JSON.parse(shaEmpty.results[0].text).sha256,
    'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855')
})


test('job: start, read output by offset, kill and list', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const jid = fake.apiId('job')

  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: jid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  const start = await call(401, 'start', { command: 'printf hello; sleep 0.3; printf world; printf oops >&2' })
  assert.strictEqual(start.ok, true)
  const sj = JSON.parse(start.results[0].text)
  assert.strictEqual(sj.status, 'running')
  const id = sj.id
  assert.ok(id.startsWith('job-'))

  // read while it runs
  await sleep(150)
  const o1 = JSON.parse((await call(402, 'output', { id })).results[0].text)
  assert.strictEqual(o1.status, 'running')
  assert.match(o1.stdout, /hello/)
  const off1 = o1.offset

  // waiting for the end and reading from the offset: only the new part
  await sleep(400)
  const o2 = JSON.parse((await call(403, 'output', { id, offset: off1 })).results[0].text)
  assert.strictEqual(o2.status, 'completed')
  assert.strictEqual(o2.stdout, 'world')
  assert.match(o2.stderr, /oops/)
  assert.strictEqual(o2.code, 0)
  assert.strictEqual(typeof o2.tookMs, 'number')
  assert.strictEqual(o2.sandbox, 'none')

  const list = JSON.parse((await call(404, 'list', {})).results[0].text)
  assert.ok(list.jobs.some((j) => j.id === id && j.status === 'completed'))

  // a job that ignores nothing gets SIGTERM and becomes killed
  const started = JSON.parse((await call(405, 'start', { command: 'sleep 5' })).results[0].text)
  const killed = JSON.parse((await call(406, 'kill', { id: started.id, signal: 'SIGTERM' })).results[0].text)
  assert.strictEqual(killed.status, 'stopping')
  await sleep(300)
  const o3 = JSON.parse((await call(407, 'output', { id: started.id })).results[0].text)
  assert.strictEqual(o3.status, 'killed')
  const nope = await call(408, 'output', { id: 'job-nope' })
  assert.strictEqual(nope.code, 'no_such_job')
})


test('files: copyFromDevice uploads, copyToDevice downloads and verifies sha256', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-tr-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const tid = fake.apiId('files')

  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: tid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  // upload: the node sends the file bytes
  const src = join(dir, 'up.bin')
  const content = Buffer.from('привет transfer — 123\n')
  writeFileSync(src, content)
  const uploadPromise = fake.waitUpload(501)
  const upRes = await call(501, 'copyFromDevice', { path: src })
  assert.strictEqual(upRes.ok, true)
  const entry = await uploadPromise
  assert.strictEqual(entry.headers.authorization, 'Bearer node-token')
  assert.deepStrictEqual(entry.raw, content)
  assert.match(entry.headers['x-mode'], /^[0-7]+$/)
  const upj = JSON.parse(upRes.results[0].text)
  assert.strictEqual(upj.bytes, content.length)
  assert.strictEqual(upj.sha256, createHash('sha256').update(content).digest('hex'))

  // download: the server sends the bytes and names the sha256
  const dlContent = 'скачано с сервера\n'
  fake.downloads.set(502, { content: dlContent, sha256: createHash('sha256').update(dlContent).digest('hex') })
  const dst = join(dir, 'down', 'file.txt')
  const dlRes = await call(502, 'copyToDevice', { path: dst })
  assert.strictEqual(dlRes.ok, true)
  assert.strictEqual(readFileSync(dst, 'utf8'), dlContent)
  assert.strictEqual(existsSync(dst + '.inprogress'), false)
  assert.strictEqual(JSON.parse(dlRes.results[0].text).sha256,
    createHash('sha256').update(dlContent).digest('hex'))

  // a wrong sha256 is refused and no file is left behind
  fake.downloads.set(503, { content: 'битые данные', sha256: '0'.repeat(64) })
  const badDst = join(dir, 'bad.txt')
  const bad = await call(503, 'copyToDevice', { path: badDst })
  assert.strictEqual(bad.ok, false)
  assert.strictEqual(bad.code, 'hash_mismatch')
  assert.strictEqual(existsSync(badDst), false)
  assert.strictEqual(existsSync(badDst + '.inprogress'), false)

  // a path outside the roots is refused before any request
  const denied = await call(504, 'copyFromDevice', { path: '/etc/hostname' })
  assert.strictEqual(denied.ok, false)
  assert.strictEqual(denied.code, 'path_denied')
})

test('arenaFile: all big pools live in one file-backed mapping', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-backing-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const arenaPath = join(dir, 'arena.bin')
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]`, arenaFile: arenaPath })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const st = await status(home.sock)
  assert.strictEqual(st.backing.mode, 'file')
  assert.ok(st.backing.bytes >= 2 * 1024 * 1024)
  // POSIX: the file is unlinked right after mmap, the inode lives on
  assert.strictEqual(existsSync(arenaPath), false)

  // everything still works on the backed pools
  const r = fake.waitResult(601)
  fake.queue.push({
    seq: 601, api: 1, method: 'exec',
    args: { command: 'printf backed-ok' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 601
  fake.pushState()
  const res = await r
  assert.strictEqual(res.results[0].text, 'backed-ok')
})

test('arenaFile: an unusable path falls back to memory with a warning', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake, { arenaFile: '/nonexistent-cdshnc-dir/arena.bin' })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const st = await status(home.sock)
  assert.strictEqual(st.backing.mode, 'memory')

  const r = fake.waitResult(602)
  fake.queue.push({
    seq: 602, api: 1, method: 'exec',
    args: { command: 'printf memory-ok' }, timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 602
  fake.pushState()
  assert.strictEqual((await r).results[0].text, 'memory-ok')
})

test('pipeFromDevice streams a command output to the host, pipeToDevice feeds it in', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-pipe-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const sid = fake.apiId('shell')

  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: sid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  // from: the command's stdout reaches the server, the result names pendingPath
  const up = fake.waitUpload(701)
  const res = await call(701, 'pipeFromDevice', { command: 'printf hello-pipe', hostPath: '/host/out.bin' })
  assert.strictEqual(res.ok, true, JSON.stringify(res))
  assert.strictEqual(res.pendingPath, '/host/out.bin.inprogress')
  const payload = JSON.parse(res.results[0].text)
  assert.strictEqual(payload.bytes, 10)
  assert.strictEqual(payload.exitCode, 0)
  const entry = await up
  assert.strictEqual(entry.raw.toString('utf8'), 'hello-pipe')

  // a non-zero exit is a verdict, not a crash
  const bad = await call(702, 'pipeFromDevice', { command: 'echo boom >&2; exit 3', hostPath: '/host/bad.bin' })
  assert.strictEqual(bad.ok, false)
  assert.strictEqual(bad.code, 'exit_nonzero')
  assert.match(bad.message, /exit code 3/)
  assert.match(JSON.parse(bad.results[0].text).stderr, /boom/)

  // to: the server's bytes become the command's stdin
  fake.downloads.set(703, { content: 'строка-из-сервера', sha256: null })
  const outFile = join(dir, 'stdin.txt')
  const res2 = await call(703, 'pipeToDevice', { command: `cat > ${outFile}`, hostPath: '/host/in.bin' })
  assert.strictEqual(res2.ok, true, JSON.stringify(res2))
  assert.strictEqual(readFileSync(outFile, 'utf8'), 'строка-из-сервера')
  assert.strictEqual(JSON.parse(res2.results[0].text).bytes, Buffer.byteLength('строка-из-сервера'))

  // an empty stream is a legitimate result, flagged as stopped by the sink
  fake.downloads.set(704, { content: '', sha256: null })
  const res3 = await call(704, 'pipeToDevice', { command: 'cat', hostPath: '/host/empty.bin' })
  assert.strictEqual(res3.ok, true)
  assert.strictEqual(JSON.parse(res3.results[0].text).stoppedBySink, true)

  // a non-zero exit is a verdict here too
  fake.downloads.set(705, { content: 'x', sha256: null })
  const res4 = await call(705, 'pipeToDevice', { command: 'cat >/dev/null; exit 4', hostPath: '/host/fail.bin' })
  assert.strictEqual(res4.ok, false)
  assert.strictEqual(res4.code, 'exit_nonzero')
})

test('pipes stream 1 MiB through a 64 KiB ring in both directions', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-pipe2-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const sid = fake.apiId('shell')
  const memBefore = (await status(home.sock)).mem

  const up = fake.waitUpload(801)
  const r1 = fake.waitResult(801)
  fake.queue.push({
    seq: 801, api: sid, method: 'pipeFromDevice',
    args: { command: 'head -c 1048576 /dev/zero', hostPath: '/host/big.bin' }, timeout: 30,
  })
  fake.maxCommandno = 801
  fake.pushState()
  const entry = await up
  const res1 = await r1
  assert.strictEqual(entry.raw.length, 1048576)
  assert.strictEqual(res1.ok, true)
  assert.strictEqual(JSON.parse(res1.results[0].text).bytes, 1048576)

  const big = 'b'.repeat(1048576)
  fake.downloads.set(802, { content: big, sha256: null })
  const out = join(dir, 'big.txt')
  const r2 = fake.waitResult(802)
  fake.queue.push({
    seq: 802, api: sid, method: 'pipeToDevice',
    args: { command: `cat > ${out}`, hostPath: '/host/big2.bin' }, timeout: 30,
  })
  fake.maxCommandno = 802
  fake.pushState()
  const res2 = await r2
  assert.strictEqual(res2.ok, true)
  assert.strictEqual(readFileSync(out, 'utf8').length, 1048576)
  assert.strictEqual(JSON.parse(res2.results[0].text).bytes, 1048576)

  // a second round: after the buffers reached their size nothing grows any more
  const memMid = (await status(home.sock)).mem
  const up2 = fake.waitUpload(803)
  const r3 = fake.waitResult(803)
  fake.queue.push({
    seq: 803, api: sid, method: 'pipeFromDevice',
    args: { command: 'head -c 1048576 /dev/zero', hostPath: '/host/big3.bin' }, timeout: 30,
  })
  fake.maxCommandno = 803
  fake.pushState()
  await up2
  assert.strictEqual((await r3).ok, true)
  fake.downloads.set(804, { content: big, sha256: null })
  const r4 = fake.waitResult(804)
  fake.queue.push({
    seq: 804, api: sid, method: 'pipeToDevice',
    args: { command: `cat > ${out}`, hostPath: '/host/big4.bin' }, timeout: 30,
  })
  fake.maxCommandno = 804
  fake.pushState()
  const res4 = await r4
  assert.strictEqual(res4.ok, true, JSON.stringify(res4))
  const memAfter = (await status(home.sock)).mem
  assert.strictEqual(memAfter.blocks, memMid.blocks, `${JSON.stringify(memMid)} → ${JSON.stringify(memAfter)}`)
  assert.strictEqual(memAfter.allocs, memMid.allocs, `${JSON.stringify(memMid)} → ${JSON.stringify(memAfter)}`)
  assert.strictEqual(memBefore.allocs < memAfter.allocs || memBefore.allocs === memAfter.allocs, true)
})


test('control API: events and naming go to the server and come back', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const naming = await ctl(home.sock, 'POST', '/rpc', { id: 11, method: 'naming.get' })
  assert.strictEqual(naming.status, 200)
  assert.strictEqual(naming.json.id, 11)
  assert.deepStrictEqual(naming.json.result, { node: 7, name: 'ai', aliases: ['Хост для Кеши'] })

  const set = await ctl(home.sock, 'POST', '/rpc', {
    id: 'n2', method: 'naming.set', params: { name: 'nbw', aliases: ['a', 'b'] },
  })
  assert.strictEqual(set.status, 200)
  assert.strictEqual(set.json.id, 'n2')
  assert.deepStrictEqual(set.json.result, { node: 7, name: 'nbw', aliases: ['a', 'b'], rejected: [] })
  const put = fake.requests.find((r) => r.path === '/dsh-nodes/v1/naming' && r.method === 'PUT')
  assert.strictEqual(put.headers.authorization, 'Bearer node-token')
  assert.deepStrictEqual(put.body, { name: 'nbw', aliases: ['a', 'b'] })

  const ev = await ctl(home.sock, 'POST', '/rpc', {
    id: 12, method: 'event.send', params: { type: 'new-session', session: 's-1' },
  })
  assert.strictEqual(ev.status, 200)
  assert.deepStrictEqual(ev.json.result, { accepted: true, device: 'ai' })
  const evReq = fake.requests.find((r) => r.path === '/dsh-nodes/v1/events')
  assert.deepStrictEqual(evReq.body, { type: 'new-session', session: 's-1' })

  // the server's refusal comes back as an error, not a crash
  fake.eventsDisabled = true
  const bad = await ctl(home.sock, 'POST', '/rpc', { id: 13, method: 'event.send', params: { type: 'new-session' } })
  assert.strictEqual(bad.json.id, 13)
  assert.strictEqual(bad.json.error.code, 'events_disabled')

  // the client is alive and still serves the control API
  const st = await status(home.sock)
  assert.strictEqual(st.wsConnected, true)
})


test('a ".." in a path cannot escape the roots', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-esc-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const root = join(dir, 'wd')
  mkdirSync(root)
  const home = makeHome(t, fake, { workdir: root, roots: `[${root}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const fid = fake.apiId('files')

  const escape = join(root, 'newdir', '..', '..', 'escaped.txt')
  const p = fake.waitResult(901)
  fake.queue.push({ seq: 901, api: fid, method: 'write', args: { path: escape, content: 'x' }, timeout: 10, sandbox: { mode: 'full' } })
  fake.maxCommandno = 901
  fake.pushState()
  const res = await p
  assert.strictEqual(res.ok, false)
  assert.strictEqual(res.code, 'path_denied')
  assert.strictEqual(existsSync(join(dir, 'escaped.txt')), false)
})

test('the node cap narrows the sandbox mode even when the server asks for full', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-cap-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]`, max: 'ro', base: 'ro' })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const p = fake.waitResult(902)
  fake.queue.push({
    seq: 902, api: 1, method: 'exec',
    args: { command: `(touch ${dir}/x 2>/dev/null && echo wrote || echo denied)` },
    timeout: 10, sandbox: { mode: 'full' },
  })
  fake.maxCommandno = 902
  fake.pushState()
  const res = await p
  assert.strictEqual(res.results[0].text, 'denied\n')
  const report = JSON.parse(res.results.at(-1).text)
  assert.strictEqual(report.sandbox.mode, 'ro')
  assert.strictEqual(report.sandbox.enforcement, 'bwrap')
})

test('an approved command is not narrowed to base: the approval is a string id', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-approved-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]`, max: 'full', base: 'rw', approver: 'local' })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')

  const run = async (seq, extra) => {
    const p = fake.waitResult(seq)
    fake.queue.push({
      seq, api: 1, method: 'exec', args: { command: 'echo ok' },
      timeout: 10, sandbox: { mode: 'full' }, ...extra,
    })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }

  // the server puts the approval id here as a string (spec: approved: string)
  const yes = await run(911, { approved: 'dsh-6f0a06e2-6b5e-4b8c-9f3e-2b0e1c2d3e4f' })
  assert.strictEqual(JSON.parse(yes.results.at(-1).text).sandbox.mode, 'full')
  // no approval, or an empty one, leaves the command at the base mode
  const no = await run(912, {})
  assert.strictEqual(JSON.parse(no.results.at(-1).text).sandbox.mode, 'rw')
  const empty = await run(913, { approved: '' })
  assert.strictEqual(JSON.parse(empty.results.at(-1).text).sandbox.mode, 'rw')
})

test('job output larger than the 256-byte init buffer comes whole', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const jid = fake.apiId('job')
  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: jid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }
  const st = JSON.parse((await call(903, 'start', { command: 'head -c 1600 /dev/zero | tr "\\0" z' })).results[0].text)
  await sleep(300)
  const o = JSON.parse((await call(904, 'output', { id: st.id })).results[0].text)
  assert.strictEqual(o.stdout.length, 1600)
})

test('files.read of 300 KiB succeeds (fits the arena)', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-r300-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const fid = fake.apiId('files')
  const file = join(dir, 'big.txt')
  writeFileSync(file, 'a'.repeat(300 * 1024))
  const p = fake.waitResult(905)
  fake.queue.push({ seq: 905, api: fid, method: 'read', args: { path: file, limit: 307200 }, timeout: 10, sandbox: { mode: 'full' } })
  fake.maxCommandno = 905
  fake.pushState()
  const res = await p
  assert.strictEqual(res.ok, true)
  assert.strictEqual(JSON.parse(res.results[0].text).text.length, 300 * 1024)
})

test('4001 replaced stops the process', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { child, ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const exited = new Promise((resolve) => child.on('exit', (code) => resolve(code)))
  fake.ws.close(4001, 'replaced')
  const code = await exited
  assert.strictEqual(code, 0)
})

test('pipe timeoutMs is honoured in milliseconds', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const sid = fake.apiId('shell')
  const p = fake.waitResult(906)
  fake.queue.push({
    seq: 906, api: sid, method: 'pipeFromDevice',
    args: { command: 'sleep 5', hostPath: '/host/x', timeoutMs: 300 }, timeout: 30,
  })
  fake.maxCommandno = 906
  fake.pushState()
  const started = Date.now()
  const res = await p
  assert.strictEqual(res.ok, false)
  assert.strictEqual(res.code, 'timeout')
  assert.ok(Date.now() - started < 2500, 'timeoutMs 300 must fire quickly')
})


test('a daemon without a token enrolls itself and saves the issued token', async (t) => {
  const fake = await new FakeNode().start(t)
  fake.enrollApproveAfter = 1
  const home = makeHome(t, fake)
  rmSync(join(home.dir, 'credentials.yaml'))
  const { ready } = startClient(t, home)
  await ready
  const post = await waitFor(
    () => fake.requests.find((r) => r.method === 'POST' && r.path === '/dsh-nodes/v1/enroll'),
    'enroll POST', 4000)
  assert.ok(post.body.uuid && typeof post.body.uuid === 'string')
  assert.ok(post.body.nonce && typeof post.body.nonce === 'string')
  assert.match(readFileSync(join(home.dir, 'config.yaml'), 'utf8'), new RegExp(`id: "${post.body.uuid}"`))
  await waitFor(() => fake.connections >= 1, 'websocket after enrollment approval', 10000)
  const creds = readFileSync(join(home.dir, 'credentials.yaml'), 'utf8')
  assert.match(creds, /client_nonce:/)
  assert.ok(creds.includes(fake.token), 'the issued token is saved')
  const announce = fake.requests.find((r) => r.method === 'PUT' && r.path === '/dsh-nodes/v1/announce')
  assert.ok(announce && announce.headers.authorization === `Bearer ${fake.token}`)
})

test('a rejected token (401) is cleared and the daemon enrolls again', async (t) => {
  const fake = await new FakeNode().start(t)
  fake.enrollApproveAfter = 1
  const home = makeHome(t, fake)
  writeFileSync(join(home.dir, 'credentials.yaml'),
    `servers:\n  - url: ${fake.base}\n    token: stale-token\n`)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(
    () => fake.requests.find((r) => r.method === 'POST' && r.path === '/dsh-nodes/v1/enroll'),
    'enroll POST after 401', 5000)
  await waitFor(() => fake.connections >= 1, 'websocket after re-enrollment', 10000)
  const creds = readFileSync(join(home.dir, 'credentials.yaml'), 'utf8')
  assert.ok(!creds.includes('stale-token'), 'the rejected token is gone')
  assert.ok(creds.includes(fake.token), 'the new token is saved')
  assert.match(creds, /client_nonce:/)
})

test('a stale client_epoch adopts the server number and announces again', async (t) => {
  const fake = await new FakeNode().start(t)
  fake.clientEpoch = 3
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  // first announce (1) gets 409 with client_epoch=3, the client adopts it and sends 4
  const announces = await waitFor(
    () => {
      const list = fake.requests.filter((r) => r.path === '/dsh-nodes/v1/announce')
      return list.length >= 2 ? list : null
    }, 'second announce')
  assert.deepStrictEqual(announces.map((r) => r.body.client_epoch), [1, 4])
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  const state = await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'state frame')
  assert.strictEqual(state.client_epoch, 4)
  const st = await status(home.sock)
  assert.strictEqual(st.clientEpoch, 4)
})

test('a stale client_epoch without the server number still exits 0', async (t) => {
  const fake = await new FakeNode().start(t)
  fake.clientEpoch = 3
  fake.noEpochHint = true
  const home = makeHome(t, fake)
  const { child, ready } = startClient(t, home)
  await ready
  const exited = new Promise((resolve) => child.on('exit', (code) => resolve(code)))
  const code = await exited
  assert.strictEqual(code, 0)
})


test('commands inherit the daemon environment and locale (no forced C locale)', async (t) => {
  const fake = await new FakeNode().start(t)
  const home = makeHome(t, fake)
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const jid = fake.apiId('job')
  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: jid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }
  const st = JSON.parse((await call(911, 'start', { command: 'printf "%s|%s" "$LC_ALL" "$LANG"' })).results[0].text)
  await sleep(300)
  const o = JSON.parse((await call(912, 'output', { id: st.id })).results[0].text)
  const want = `${process.env.LC_ALL ?? ''}|${process.env.LANG ?? ''}`
  assert.strictEqual(o.stdout, want)
})

test('files: copyToDevice mode must be an octal string, not silently chmod 0', async (t) => {
  const fake = await new FakeNode().start(t)
  const dir = mkdtempSync(join(tmpdir(), 'cdshnc-mode-'))
  t.after(() => rmSync(dir, { recursive: true, force: true }))
  const home = makeHome(t, fake, { workdir: dir, roots: `[${dir}]` })
  const { ready } = startClient(t, home)
  await ready
  await waitFor(() => fake.connections >= 1, 'websocket connection')
  await waitFor(() => fake.frames.find((f) => f.t === 'state'), 'first state')
  const tid = fake.apiId('files')
  const call = async (seq, method, args) => {
    const p = fake.waitResult(seq)
    fake.queue.push({ seq, api: tid, method, args, timeout: 10, sandbox: { mode: 'full' } })
    fake.maxCommandno = seq
    fake.pushState()
    return p
  }
  const dst = join(dir, 'x.bin')
  const bad = await call(913, 'copyToDevice', { path: dst, hostPath: '/host/x', mode: 'overwrite' })
  assert.strictEqual(bad.ok, false)
  assert.strictEqual(bad.code, 'bad_args')
  assert.strictEqual(existsSync(dst), false)

  fake.downloads.set(914, { content: 'data', sha256: null })
  const ok = await call(914, 'copyToDevice', { path: dst, hostPath: '/host/x', mode: '0640' })
  assert.strictEqual(ok.ok, true)
  assert.strictEqual(statSync(dst).mode & 0o777, 0o640)
})
