import fs from 'node:fs'
import http from 'node:http'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import DigestClient from 'digest-fetch'

const PORT = 3001
const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..')
const CAPTURE_DIR = path.join(ROOT, 'captures')
fs.mkdirSync(CAPTURE_DIR, { recursive: true })

// ============================================================================
// Cameras (ESP32-CAMs on the shared Wi-Fi)
// ============================================================================
//
// Each camera answers as cam<N>.local. If that name doesn't resolve on this
// computer, set the camera's IP instead (it prints it on its Serial Monitor):
//   CAM1_HOST=192.168.137.23    (in printer_keys.env, or the shell)
// CAMERA_COUNT sets how many cameras there are (default 2: Cam A = cam1, Cam B = cam2).
// Cam A also carries the link to the Nano (see "Carriage" below).

const CAMERA_COUNT = Number(process.env.CAMERA_COUNT) || 2
const CAM_LABELS = ['Cam A', 'Cam B', 'Cam C', 'Cam D', 'Cam E', 'Cam F', 'Cam G', 'Cam H']
const POLL_MS = 5_000
const SNAP_TIMEOUT_MS = 10_000

const cameras = Array.from({ length: CAMERA_COUNT }, (_, i) => {
  const id = i + 1
  return {
    id,
    name: `CAM-${id}`,
    label: CAM_LABELS[i] ?? `CAM-${id}`,
    host: process.env[`CAM${id}_HOST`] || `cam${id}.local`,
    ip: null,          // learned from /info, so we don't need a name lookup every time
    online: false,
    lastSeen: null,
    info: null,
    error: 'not checked yet',
    rotation: 0,       // degrees clockwise to turn its picture upright (camera_settings.json)
    txDbm: null,       // Wi-Fi transmit power to keep it at (camera_settings.json); null = firmware default
    mirror: false,     // show the picture mirrored left-right, as you see it on screen (camera_settings.json)
  }
})

// ----------------------------------------------------------------------------
// Picture rotation. The cameras are mounted turned on the head, so their
// pictures come out sideways. Each camera has a rotation (0/90/180/270 degrees
// clockwise), set with the Rotate button and kept in camera_settings.json.
//   - live view: the page turns the picture with CSS
//   - saved photos: tagged with the standard EXIF "Orientation" flag, so every
//     browser and photo viewer shows them upright (the picture data itself is
//     untouched, so nothing is lost)
// ----------------------------------------------------------------------------
const SETTINGS_FILE = path.join(ROOT, 'camera_settings.json')
try {
  const saved = JSON.parse(fs.readFileSync(SETTINGS_FILE, 'utf8'))
  for (const cam of cameras) {
    const r = saved[cam.name]?.rotation
    if ([0, 90, 180, 270].includes(r)) cam.rotation = r
    if (typeof saved[cam.name]?.mirror === 'boolean') cam.mirror = saved[cam.name].mirror
    const tx = saved[cam.name]?.txDbm
    if (typeof tx === 'number' && tx >= 8 && tx <= 20) cam.txDbm = tx
  }
} catch {
  // no settings yet: every camera starts at 0
}
const saveCameraSettings = () => fs.promises.writeFile(SETTINGS_FILE,
  JSON.stringify(Object.fromEntries(cameras.map((cam) => [cam.name, { rotation: cam.rotation, mirror: cam.mirror, txDbm: cam.txDbm }])), null, 2) + '\n')

// EXIF orientation values for "turn this many degrees clockwise to view".
const EXIF_ORIENTATION = { 0: 1, 90: 6, 180: 3, 270: 8 }

// Returns the JPEG with a tiny EXIF block holding only the Orientation tag,
// placed right after the start-of-image marker. ESP32 JPEGs carry no EXIF.
function withOrientation(jpeg, rotation) {
  if (!rotation) return jpeg
  const tiff = Buffer.from([
    0x4d, 0x4d, 0x00, 0x2a, 0x00, 0x00, 0x00, 0x08, // big-endian TIFF header, first IFD at 8
    0x00, 0x01,                                     // 1 entry
    0x01, 0x12, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, // tag 0x0112 Orientation, SHORT, count 1
    0x00, EXIF_ORIENTATION[rotation], 0x00, 0x00,   // value
    0x00, 0x00, 0x00, 0x00,                         // no next IFD
  ])
  const payload = Buffer.concat([Buffer.from('Exif\0\0', 'binary'), tiff])
  const len = payload.length + 2
  const app1 = Buffer.concat([Buffer.from([0xff, 0xe1, len >> 8, len & 0xff]), payload])
  return Buffer.concat([jpeg.subarray(0, 2), app1, jpeg.subarray(2)])
}

// Cam B has its Wi-Fi off and sends its pictures to Cam A over a wire
// (firmware/common/camlink.h, 2026-12-17): it is reached through Cam A's
// /b/... pages. Set CAM2_DIRECT=1 for a Cam B with its own Wi-Fi.
const viaCam = (cam) => (cam.id === 2 && !process.env.CAM2_DIRECT ? cameras[0] : null)
const hostOf = (cam) => {
  const via = viaCam(cam)
  return via ? via.ip || via.host : cam.ip || cam.host
}
const cameraBase = (cam) => `http://${hostOf(cam)}${viaCam(cam) ? '/b' : ''}`
const streamPort = (cam) => (viaCam(cam) ? 82 : 81)

// Sensor flips that make the picture look mirrored left-right on screen.
function flipFor(cam) {
  const sideways = cam.rotation === 90 || cam.rotation === 270
  return { h: cam.mirror && !sideways ? 1 : 0, v: cam.mirror && sideways ? 1 : 0 }
}

// once = true: a single check now (Refresh button), without starting another
// repeating loop (the normal loop keeps running on its own timer).
async function pollCamera(cam, once = false) {
  try {
    const response = await fetch(`${cameraBase(cam)}/info`, { signal: AbortSignal.timeout(4_000) })
    if (!response.ok) throw new Error(`camera returned HTTP ${response.status}`)
    const info = await response.json()
    if (!cam.online)
      console.log(`${cam.name} online at ${info.ip} (${viaCam(cam) ? `through ${viaCam(cam).label}'s wire` : cam.host})`)
    cam.info = info
    cam.ip = info.ip || null
    cam.online = true
    cam.lastSeen = Date.now()
    cam.error = null
    cam.misses = 0
    // Mirror: done on the sensor, so live view and photos match. "Left-right on
    // screen" is up-down on the sensor when the picture is turned 90/270.
    if (typeof info.flipH === 'number') {
      const { h, v } = flipFor(cam)
      if (info.flipH !== h || info.flipV !== v) {
        await fetch(`${cameraBase(cam)}/flip?h=${h}&v=${v}`, { signal: AbortSignal.timeout(4_000) })
        console.log(`${cam.label}: mirror ${cam.mirror ? 'on' : 'off'} (sensor h=${h} v=${v})`)
      }
    }
    // Keep its Wi-Fi power where camera_settings.json says. The camera forgets
    // a /txpower change when it restarts, so put it back every time it differs.
    // At most once a minute: some boards cap the power lower (Cam A reads back
    // 15.5 dBm), and setting it again every poll only disturbs the radio.
    if (
      cam.txDbm !== null &&
      typeof info.txDbm === 'number' &&
      Math.abs(info.txDbm - cam.txDbm) > 0.6 &&
      Date.now() - (cam.txTriedAt ?? 0) > 60_000
    ) {
      cam.txTriedAt = Date.now()
      await fetch(`${cameraBase(cam)}/txpower?dbm=${cam.txDbm}`, { signal: AbortSignal.timeout(4_000) })
      console.log(`${cam.label}: Wi-Fi power set to ${cam.txDbm} dBm (was ${info.txDbm})`)
    }
  } catch (error) {
    cam.misses = (cam.misses ?? 0) + 1
    if (cam.misses < 3 && cam.online) {
      if (!once) setTimeout(() => pollCamera(cam), POLL_MS)
      return // one slow answer: keep it online for now
    }
    if (cam.online) console.warn(`${cam.name} went offline: ${error.message}`)
    cam.online = false
    cam.ip = null // its address may have changed: look the name up again next time
    cam.error = describeFetchError(error)
  }
  if (!once) setTimeout(() => pollCamera(cam), POLL_MS)
}

function describeFetchError(error) {
  if (error.name === 'TimeoutError') return 'no answer (timed out)'
  const code = error.cause?.code
  if (code === 'ENOTFOUND' || code === 'EAI_AGAIN') return 'name not found on the network'
  if (code === 'ECONNREFUSED') return 'refused the connection'
  if (code === 'EHOSTUNREACH' || code === 'ENETUNREACH') return 'not reachable'
  return error.message
}

// Fetches one fresh JPEG from a camera, retrying once (an ESP32 now and then
// misses a frame).
async function grabJpeg(cam) {
  let lastError
  for (let attempt = 1; attempt <= 2; attempt++) {
    try {
      const response = await fetch(`${cameraBase(cam)}/capture?t=${Date.now()}`, {
        signal: AbortSignal.timeout(SNAP_TIMEOUT_MS),
      })
      if (!response.ok) throw new Error(`camera returned HTTP ${response.status}`)
      const jpeg = Buffer.from(await response.arrayBuffer())
      if (jpeg.length < 100 || jpeg[0] !== 0xff || jpeg[1] !== 0xd8) {
        throw new Error('camera sent something that is not a JPEG')
      }
      return jpeg
    } catch (error) {
      lastError = error
      console.warn(`${cam.name} snapshot attempt ${attempt} failed: ${describeFetchError(error)}`)
    }
  }
  throw new Error(describeFetchError(lastError))
}

// "2026-12-16_21-30-05-123" in local time: sorts by time, safe in file names.
function timestamp(date = new Date()) {
  const p = (n, w = 2) => String(n).padStart(w, '0')
  return `${date.getFullYear()}-${p(date.getMonth() + 1)}-${p(date.getDate())}_` +
    `${p(date.getHours())}-${p(date.getMinutes())}-${p(date.getSeconds())}-${p(date.getMilliseconds(), 3)}`
}

// printer (optional): name of the printer this photo is of, added to the file
// name: cam1_2026-12-17_10-00-00-000_Tigress.jpg
async function snap(cam, stamp = timestamp(), printer = null) {
  const started = Date.now()
  const jpeg = withOrientation(await grabJpeg(cam), cam.rotation)
  const file = printer ? `cam${cam.id}_${stamp}_${safeName(printer)}.jpg` : `cam${cam.id}_${stamp}.jpg`
  await fs.promises.writeFile(path.join(CAPTURE_DIR, file), jpeg)
  console.log(`${cam.name}: saved ${file} (${Math.round(jpeg.length / 1024)} KB, ${Date.now() - started} ms)`)
  const entry = captureEntry(file, jpeg.length, Date.now())
  if (entry.printer) lastScans.set(entry.printer, entry)
  return entry
}

const safeName = (name) => name.replace(/[^A-Za-z0-9-]/g, '-')

// cam<N>_<timestamp>[_<Printer>].jpg. The plain form is what "Snap" saves.
const CAPTURE_NAME = /^cam(\d+)_([\w-]+)\.jpg$/
const PRINTER_CAPTURE = /^cam(\d+)_\d{4}-\d\d-\d\d_\d\d-\d\d-\d\d-\d{3}_([A-Za-z0-9-]+)\.jpg$/

function captureEntry(file, bytes, mtimeMs) {
  const match = CAPTURE_NAME.exec(file)
  const printerMatch = PRINTER_CAPTURE.exec(file)
  const printer = printerMatch ? (printers.find((p) => safeName(p.name) === printerMatch[2])?.name ?? printerMatch[2]) : null
  return { file, url: `/captures/${file}`, cam: match ? Number(match[1]) : null, printer, bytes, takenAt: mtimeMs }
}

async function listCaptures(limit) {
  const files = (await fs.promises.readdir(CAPTURE_DIR)).filter((f) => CAPTURE_NAME.test(f))
  const entries = await Promise.all(files.map(async (file) => {
    const stat = await fs.promises.stat(path.join(CAPTURE_DIR, file))
    return captureEntry(file, stat.size, stat.mtimeMs)
  }))
  return entries.sort((a, b) => b.takenAt - a.takenAt).slice(0, limit)
}

const publicCamera = ({ id, name, label, host, ip, online, lastSeen, info, error, rotation, mirror }) =>
  ({ id, name, label, host, ip, online, lastSeen, info, error, rotation, mirror })

// Sets a camera's flash LED (0-100 %).
async function setLight(cam, level) {
  const response = await fetch(`${cameraBase(cam)}/flash?level=${level}`, { signal: AbortSignal.timeout(4_000) })
  if (!response.ok) throw new Error(`camera returned HTTP ${response.status}`)
}

// ============================================================================
// Carriage (the Nano, reached through Cam A)
// ============================================================================
//
// Path of a command: this backend -> Cam A over Wi-Fi (HTTP /carriage/...)
// -> Nano over the serial wires (Nano D11/D12 <-> Cam A IO15/IO14). Cam A answers with the Nano's latest
// STAT line already split into numbers.
//
// Safety: Cam A stops a move it started (sends "!") if it hasn't heard from
// this backend for 3 s, e.g. the laptop went to sleep. The status poll below
// is what keeps it fed: every 500 ms while the carriage moves.

const CARRIAGE_CAM = Number(process.env.CARRIAGE_CAM) || 1 // Cam A
const STEPS_PER_MM = 80
const CARRIAGE_IDLE_MS = 2_000
const CARRIAGE_MOVING_MS = 500
const camAAuth = process.env.CAMA_PASS
  ? 'Basic ' + Buffer.from(`admin:${process.env.CAMA_PASS}`).toString('base64')
  : null

const carriage = {
  online: false,
  error: 'not checked yet',
  lastSeen: null,
  status: null, // Cam A's /carriage/status answer
}
let carriageJob = null // name of the running scan, so only one runs at a time

const carriageCam = () => cameras.find((cam) => cam.id === CARRIAGE_CAM)

async function camA(pathAndQuery, timeoutMs = 4_000) {
  const cam = carriageCam()
  if (!cam) throw new Error(`No camera ${CARRIAGE_CAM} (CAMERA_COUNT is ${CAMERA_COUNT})`)
  const response = await fetch(`${cameraBase(cam)}${pathAndQuery}`, {
    signal: AbortSignal.timeout(timeoutMs),
    headers: camAAuth ? { Authorization: camAAuth } : {},
  })
  const body = await response.json().catch(() => null)
  if (response.status === 401) throw new Error('Cam A wants a password: set CAMA_PASS in printer_keys.env')
  if (!response.ok) throw new Error(body?.error ?? `Cam A returned HTTP ${response.status}`)
  return body
}

// Cam A's Wi-Fi sometimes takes a few seconds to answer. Only call it
// offline after 3 misses in a row, so one slow reply doesn't flip the page.
let carriageMisses = 0
async function refreshCarriage() {
  try {
    carriage.status = await camA('/carriage/status')
    carriageMisses = 0
    if (!carriage.online) console.log('Carriage link up (Cam A answering)')
    carriage.online = true
    carriage.lastSeen = Date.now()
    carriage.error = carriage.status?.link ? null : 'Cam A is up, but the Nano is not answering on the wires'
  } catch (error) {
    carriageMisses++
    if (carriageMisses < 3 && carriage.online) return carriage.status // keep the last answer for now
    if (carriage.online) console.warn(`Carriage link lost: ${error.message}`)
    carriage.online = false
    carriage.error = describeFetchError(error)
  }
  return carriage.status
}

const stat = () => (carriage.online ? carriage.status?.stat ?? null : null)
const isMoving = () => stat()?.mv === 1

// Ask Cam A for the carriage status only while someone is watching (a page
// asked within the last 10 s), during a scan, or while it moves. Otherwise Cam
// A's Wi-Fi stays quiet: it sits an inch from Cam B on the head (2026-12-17).
let lastCarriageAsk = 0
// The camera data wires to the Nano are not used (2026-12-17): the page drives
// the Nano over Bluetooth itself, so the backend never asks Cam A about the
// carriage. Set true to bring the old Wi-Fi -> Cam A -> wires path back.
const CARRIAGE_VIA_CAM_A = false
const BLUETOOTH_ONLY = 'The carriage is driven over Bluetooth from the page (Connect Bluetooth), not through Cam A'

async function pollCarriage() {
  if (!CARRIAGE_VIA_CAM_A) return
  if (Date.now() - lastCarriageAsk < 10_000 || carriageJob || isMoving()) await refreshCarriage()
  setTimeout(pollCarriage, isMoving() ? CARRIAGE_MOVING_MS : CARRIAGE_IDLE_MS)
}

// Commands the web app may send. c / c -1 (keep moving until Stop or a limit
// switch) is allowed: the Nano stops at the switch, and Cam A's watchdog stops
// it if the page goes quiet. Not allowed: l and sw (endless demo loops),
// su/smin/smax (servo calibration).
const ALLOWED_COMMANDS = [
  /^c( -1)?$/,
  /^[mg] -?\d{1,7}$/,
  /^r -?\d{1,3}(\.\d+)?$/,
  /^(hl|hr|ht|z|e|d|p|sg|son|soff)$/,
  /^v \d{1,4}$/,
  /^a \d{1,5}$/,
  /^s \d{1,3}(\.\d+)?$/,
  /^sv \d{1,3}(\.\d+)?$/,
]
const NUMBER_LIMITS = { v: [1, 8000], a: [1, 20000], s: [0, 180], sv: [0, 360] }

function checkCommand(raw) {
  const cmd = String(raw ?? '').trim().replace(/\s+/g, ' ')
  if (!ALLOWED_COMMANDS.some((re) => re.test(cmd))) return { error: `Command not allowed: "${cmd}"` }
  const [word, arg] = cmd.split(' ')
  const limits = NUMBER_LIMITS[word]
  if (limits && (Number(arg) < limits[0] || Number(arg) > limits[1])) {
    return { error: `${word} must be between ${limits[0]} and ${limits[1]}` }
  }
  return { cmd }
}

async function sendCarriageCommand(cmd) {
  const result = await camA(`/carriage/cmd?c=${encodeURIComponent(cmd)}`, 6_000)
  refreshCarriage() // pick up "moving" at once, so the fast poll starts
  return result
}

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms))

// Goes to an absolute step position and waits until the carriage is there.
async function moveAndWait(pos, timeoutMs = 120_000) {
  await sendCarriageCommand(`g ${pos}`)
  const started = Date.now()
  let sawMoving = false
  while (Date.now() - started < timeoutMs) {
    await sleep(300)
    const s = (await refreshCarriage())?.stat
    if (!carriage.online || !s) continue
    if (s.mv === 1) { sawMoving = true; continue }
    if (s.pos === pos) return
    if (sawMoving || Date.now() - started > 5_000) {
      throw new Error(`carriage stopped at ${(s.pos / STEPS_PER_MM).toFixed(1)} mm instead of ` +
        `${(pos / STEPS_PER_MM).toFixed(1)} mm (limit switch or STOP?)`)
    }
  }
  await camA('/carriage/stop').catch(() => {})
  throw new Error(`carriage didn't arrive within ${timeoutMs / 1000} s, sent STOP`)
}

// ============================================================================
// Printers (PrusaLink) and their carriage positions
// ============================================================================
//
// The list is printers.json (repo root), shared with the page. Each printer is
// asked GET /api/v1/status (PrusaLink, digest login) every 30 s. Login per
// printer, in printer_keys.env, NAME = the printer's name in capitals:
//   TIGRESS_USER=maker  TIGRESS_PASS=...    (or PRUSALINK_USER for all)
// The older MK4_USER + TIGRESS=<password> pair still works.

const PRINTER_POLL_MS = 30_000
const POSITIONS_FILE = path.join(ROOT, 'printer_positions.json')
const printers = JSON.parse(fs.readFileSync(path.join(ROOT, 'printers.json'), 'utf8'))

const printerState = new Map(printers.map((p) => [p.name, { status: 'checking', state: null, data: null }]))
const lastScans = new Map() // printer name -> newest capture of it

let positions = {}
try {
  positions = JSON.parse(fs.readFileSync(POSITIONS_FILE, 'utf8'))
} catch {
  // no positions saved yet
}
const savePositions = () => fs.promises.writeFile(POSITIONS_FILE, JSON.stringify(positions, null, 2) + '\n')

function printerLogin(printer) {
  const NAME = printer.name.toUpperCase().replace(/[^A-Z0-9]/g, '_')
  const user = process.env[`${NAME}_USER`] || process.env.PRUSALINK_USER || process.env.MK4_USER
  const pass = process.env[`${NAME}_PASS`] || process.env[NAME]
  return user && pass ? new DigestClient(user, pass) : null
}

async function pollPrinter(printer, client) {
  const entry = printerState.get(printer.name)
  try {
    const response = await client.fetch(`http://${printer.ip}/api/v1/status`, { signal: AbortSignal.timeout(10_000) })
    if (!response.ok) throw new Error(`printer returned HTTP ${response.status}`)
    const data = await response.json()
    if (entry.status !== 'online') console.log(`Printer ${printer.name} online (${data?.printer?.state ?? '?'})`)
    Object.assign(entry, { status: 'online', state: data?.printer?.state ?? null, data, error: null })
  } catch (error) {
    if (entry.status === 'online') console.warn(`Printer ${printer.name} went offline: ${describeFetchError(error)}`)
    Object.assign(entry, { status: 'offline', state: null, data: null, error: describeFetchError(error) })
  }
  setTimeout(() => pollPrinter(printer, client), PRINTER_POLL_MS)
}

function startPrinterPolls() {
  let configured = 0
  printers.forEach((printer, i) => {
    const client = printerLogin(printer)
    if (!client) {
      printerState.get(printer.name).status = 'not configured'
      return
    }
    configured++
    setTimeout(() => pollPrinter(printer, client), i * 1_500) // spread the requests out
  })
  console.log(`Printers: ${configured} of ${printers.length} have a login in printer_keys.env`)
}

function publicPrinter(printer) {
  const entry = printerState.get(printer.name)
  const data = entry.data
  return {
    ...printer,
    status: entry.status,
    error: entry.error ?? null,
    state: entry.state,
    isPrinting: entry.state === 'PRINTING', // same check as before
    job: data?.job
      ? { progress: data.job.progress ?? null, timeRemaining: data.job.time_remaining ?? null }
      : null,
    temps: data?.printer
      ? { nozzle: data.printer.temp_nozzle ?? null, bed: data.printer.temp_bed ?? null }
      : null,
    position: positions[printer.name] ?? null,
    lastScan: lastScans.get(printer.name) ?? null,
  }
}

async function loadLastScans() {
  for (const capture of (await listCaptures(5_000)).reverse()) { // oldest first, newest wins
    if (capture.printer) lastScans.set(capture.printer, capture)
  }
}

const findPrinter = (name) => printers.find((p) => p.name === decodeURIComponent(name))

function needHomed() {
  const s = stat()
  if (!s) return carriage.error ? `Carriage not reachable: ${carriage.error}` : 'Carriage not reachable'
  if (s.homed !== 1) return 'Home the carriage first (Home button), so positions mean the same thing every time'
  return null
}

async function scanPrinter(printer) {
  const saved = positions[printer.name]
  const cam = findCamera(saved.cam)
  if (!cam) throw new Error(`No camera ${saved.cam}`)
  await moveAndWait(saved.pos)
  const before = stat()?.sa ?? saved.armDeg
  await sendCarriageCommand(`s ${saved.armDeg}`)
  const speed = stat()?.sv || 60 // deg/s; 0 = instant
  await sleep(Math.min(6_000, 1_500 + (Math.abs(saved.armDeg - before) / speed) * 1_000))
  return snap(cam, timestamp(), printer.name)
}

// ----------------------------------------------------------------------------
// Live view, "newest frame" style (2026-12-17). On the busy shared Wi-Fi a
// continuous stream to the browser fell behind and froze, and Cam A serves
// only one stream at a time, so a second view hung. Now the backend keeps ONE
// stream per camera, keeps only the newest picture, and the page asks for it
// again and again (GET /api/cameras/:id/frame?after=<seq>). The page can never
// fall behind, any number of views share it, and a late frame just means the
// picture shown is a bit older. The feed stops 5 s after the last request.
// ----------------------------------------------------------------------------
const FEED_IDLE_MS = 5_000
const feeds = new Map() // cam.id -> feed

function stopFeed(feed) {
  if (feed.req) feed.req.destroy()
  feed.req = null
}

function startFeed(cam, feed) {
  // One live feed at a time (2026-12-17): two at once crowd Cam A's Wi-Fi
  // (Cam B's pictures go through it too), so starting one stops the other.
  for (const other of feeds.values()) if (other !== feed && other.req) stopFeed(other)
  const url = `http://${hostOf(cam)}:${streamPort(cam)}${viaCam(cam) ? '/b/stream' : '/stream'}?fps=${feed.fps}`
  let buf = Buffer.alloc(0)
  const req = http.get(url, { timeout: 6_000 }, (res) => {
    req.setTimeout(8_000) // no data for 8 s: drop it, the next request starts a fresh one
    res.on('data', (chunk) => {
      buf = buf.length ? Buffer.concat([buf, chunk]) : chunk
      // Each part: "Content-Length: N\r\n\r\n" then N bytes of JPEG.
      for (;;) {
        const at = buf.indexOf('Content-Length: ')
        if (at < 0) break
        const headEnd = buf.indexOf('\r\n\r\n', at)
        if (headEnd < 0) break
        const len = parseInt(buf.subarray(at + 16, headEnd).toString(), 10)
        if (!(len > 0) || len > 2_000_000) {
          buf = buf.subarray(headEnd + 4)
          continue
        }
        if (buf.length < headEnd + 4 + len) break
        feed.frame = Buffer.from(buf.subarray(headEnd + 4, headEnd + 4 + len))
        feed.seq++
        feed.at = Date.now()
        buf = buf.subarray(headEnd + 4 + len)
        for (const wake of feed.waiters.splice(0)) wake()
      }
      if (buf.length > 4_000_000) buf = Buffer.alloc(0)
      if (Date.now() - feed.wantedAt > FEED_IDLE_MS) stopFeed(feed) // nobody watching
    })
    res.on('end', () => { if (feed.req === req) feed.req = null })
  })
  req.on('timeout', () => req.destroy(new Error('no picture data')))
  req.on('error', (error) => {
    feed.error = describeFetchError(error)
    if (feed.req === req) feed.req = null
    for (const wake of feed.waiters.splice(0)) wake()
  })
  req.on('close', () => { if (feed.req === req) feed.req = null })
  feed.req = req
  feed.error = null
}

async function liveFrame(cam, request, response) {
  const params = new URL(request.url ?? '/', 'http://localhost').searchParams
  const after = Number(params.get('after')) || 0
  const fps = Math.min(25, Math.max(1, Math.round(Number(params.get('fps')) || 5)))
  let feed = feeds.get(cam.id)
  if (!feed) {
    feed = { cam, req: null, frame: null, seq: 0, at: 0, wantedAt: 0, waiters: [], fps, error: null }
    feeds.set(cam.id, feed)
  }
  feed.wantedAt = Date.now()
  if (feed.fps !== fps) {
    feed.fps = fps
    stopFeed(feed)
  }
  if (!feed.req) startFeed(cam, feed)
  // Wait (up to 4 s) for a picture newer than the one the page has.
  if (!(feed.frame && feed.seq > after)) {
    await new Promise((resolve) => {
      const t = setTimeout(resolve, 4_000)
      feed.waiters.push(() => { clearTimeout(t); resolve() })
    })
  }
  if (!(feed.frame && feed.seq > after)) {
    return sendJson(response, 504, { error: feed.error ? `${cam.label}: ${feed.error}` : `${cam.label}: no new picture yet` })
  }
  response.writeHead(200, {
    'Content-Type': 'image/jpeg',
    'Cache-Control': 'no-store',
    'X-Frame-Seq': String(feed.seq),
    'X-Frame-Age': String(Date.now() - feed.at),
  })
  response.end(feed.frame)
}

// Passes a camera's MJPEG live stream (port 81) through to the browser.
function proxyStream(cam, request, response) {
  // ?fps=N is passed on: the camera caps the stream at that frame rate.
  const fps = Number(new URL(request.url ?? '/', 'http://localhost').searchParams.get('fps'))
  const query = fps >= 1 && fps <= 25 ? `?fps=${Math.round(fps)}` : ''
  const streamPath = viaCam(cam) ? '/b/stream' : '/stream'
  const upstream = http.get(`http://${hostOf(cam)}:${streamPort(cam)}${streamPath}${query}`, { timeout: 5_000 }, (camResponse) => {
    upstream.setTimeout(0) // connected: a stream is allowed to run for hours
    response.writeHead(camResponse.statusCode ?? 502, {
      'Content-Type': camResponse.headers['content-type'] ?? 'multipart/x-mixed-replace',
      'Cache-Control': 'no-store',
    })
    camResponse.pipe(response)
  })
  upstream.on('timeout', () => upstream.destroy(new Error('no answer (timed out)')))
  upstream.on('error', (error) => {
    if (!response.headersSent) sendJson(response, 502, { error: `${cam.name}: ${describeFetchError(error)}` })
    else response.end()
  })
  // Browser closed the preview: hang up on the camera too.
  request.on('close', () => upstream.destroy())
}

// ============================================================================
// HTTP server
// ============================================================================

async function readJson(request) {
  let text = ''
  for await (const chunk of request) {
    text += chunk
    if (text.length > 10_000) throw new Error('Request too large')
  }
  try {
    return text ? JSON.parse(text) : {}
  } catch {
    return {}
  }
}

function sendJson(response, status, body) {
  response.writeHead(status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' })
  response.end(JSON.stringify(body))
}

const findCamera = (id) => cameras.find((cam) => cam.id === Number(id))

async function handle(request, response) {
  const url = new URL(request.url ?? '/', 'http://localhost')
  const route = `${request.method} ${url.pathname}`
  let match

  if (route === 'GET /api/printers') {
    return sendJson(response, 200, printers.map(publicPrinter))
  }

  if ((match = route.match(/^POST \/api\/printers\/([^/]+)\/position$/))) {
    const printer = findPrinter(match[1])
    if (!printer) return sendJson(response, 404, { error: `No printer ${match[1]}` })
    const body = await readJson(request)
    const cam = findCamera(body.cam ?? CARRIAGE_CAM)
    if (!cam) return sendJson(response, 400, { error: `No camera ${body.cam}` })
    let s
    if (Number.isInteger(body.pos) && Number.isFinite(body.armDeg)) {
      // The page read the position from the Nano itself over Bluetooth (it
      // checked homed/stopped there), so Cam A isn't needed.
      s = { pos: body.pos, sa: body.armDeg }
    } else if (!CARRIAGE_VIA_CAM_A) {
      return sendJson(response, 409, { error: 'Connect Bluetooth first: the position is read from the Nano over Bluetooth' })
    } else {
      const problem = needHomed()
      if (problem) return sendJson(response, 409, { error: problem })
      s = stat()
      if (s.mv === 1) return sendJson(response, 409, { error: 'Wait until the carriage has stopped' })
    }
    positions[printer.name] = {
      pos: s.pos,
      mm: Math.round((s.pos / STEPS_PER_MM) * 10) / 10,
      armDeg: Math.round(s.sa),
      cam: cam.id,
      savedAt: new Date().toISOString(),
    }
    await savePositions()
    console.log(`Saved position for ${printer.name}: ${positions[printer.name].mm} mm, arm ${positions[printer.name].armDeg} deg, ${cam.label}`)
    return sendJson(response, 200, publicPrinter(printer))
  }

  // Photo of a printer from its saved camera, without moving anything. Used
  // by Scan over Bluetooth: the page drives the carriage itself, then asks.
  if ((match = route.match(/^POST \/api\/printers\/([^/]+)\/photo$/))) {
    const printer = findPrinter(match[1])
    if (!printer) return sendJson(response, 404, { error: `No printer ${match[1]}` })
    const saved = positions[printer.name]
    if (!saved) return sendJson(response, 409, { error: `No saved position for ${printer.name} yet` })
    const cam = findCamera(saved.cam)
    if (!cam) return sendJson(response, 400, { error: `No camera ${saved.cam}` })
    try {
      const capture = await snap(cam, timestamp(), printer.name)
      return sendJson(response, 200, { capture, printer: publicPrinter(printer) })
    } catch (error) {
      return sendJson(response, 502, { error: `Photo of ${printer.name} failed: ${error.message}` })
    }
  }

  if ((match = route.match(/^POST \/api\/printers\/([^/]+)\/scan$/))) {
    const printer = findPrinter(match[1])
    if (!printer) return sendJson(response, 404, { error: `No printer ${match[1]}` })
    if (!positions[printer.name]) return sendJson(response, 409, { error: `No saved position for ${printer.name} yet` })
    if (!CARRIAGE_VIA_CAM_A) return sendJson(response, 409, { error: 'Connect Bluetooth first: the page drives the carriage there, then takes the photo' })
    const problem = needHomed()
    if (problem) return sendJson(response, 409, { error: problem })
    if (carriageJob) return sendJson(response, 409, { error: `Busy: ${carriageJob}` })
    if (isMoving()) return sendJson(response, 409, { error: 'The carriage is already moving' })
    carriageJob = `scanning ${printer.name}`
    try {
      const capture = await scanPrinter(printer)
      return sendJson(response, 200, { capture, printer: publicPrinter(printer) })
    } catch (error) {
      return sendJson(response, 502, { error: `Scan of ${printer.name} failed: ${error.message}` })
    } finally {
      carriageJob = null
    }
  }

  if (route === 'GET /api/carriage') {
    if (!CARRIAGE_VIA_CAM_A) return sendJson(response, 200, { online: false, link: false, bluetoothOnly: true, error: BLUETOOTH_ONLY, stat: null, job: null })
    lastCarriageAsk = Date.now()
    return sendJson(response, 200, {
      online: carriage.online,
      error: carriage.error,
      lastSeen: carriage.lastSeen,
      job: carriageJob,
      stepsPerMm: STEPS_PER_MM,
      ...(carriage.status ?? {}),
      stat: stat(),
    })
  }

  if (route === 'POST /api/carriage/command') {
    if (!CARRIAGE_VIA_CAM_A) return sendJson(response, 409, { error: BLUETOOTH_ONLY })
    const body = await readJson(request)
    const { cmd, error } = checkCommand(body.cmd)
    if (error) return sendJson(response, 400, { error })
    if (carriageJob && cmd !== 'p') return sendJson(response, 409, { error: `Busy: ${carriageJob}` })
    try {
      return sendJson(response, 200, await sendCarriageCommand(cmd))
    } catch (err) {
      return sendJson(response, 502, { error: describeFetchError(err) })
    }
  }

  if (route === 'POST /api/carriage/stop') {
    if (!CARRIAGE_VIA_CAM_A) return sendJson(response, 409, { error: BLUETOOTH_ONLY })
    try {
      const result = await camA('/carriage/stop')
      refreshCarriage()
      return sendJson(response, 200, result)
    } catch (err) {
      return sendJson(response, 502, { error: `STOP not delivered: ${describeFetchError(err)}` })
    }
  }

  if (route === 'GET /api/carriage/log') {
    if (!CARRIAGE_VIA_CAM_A) return sendJson(response, 409, { error: BLUETOOTH_ONLY })
    const since = Math.max(0, Number(url.searchParams.get('since')) || 0)
    try {
      return sendJson(response, 200, await camA(`/carriage/log?since=${since}`))
    } catch (err) {
      return sendJson(response, 502, { error: describeFetchError(err) })
    }
  }

  // Both cameras' white flash LEDs at once.
  if (route === 'POST /api/lights') {
    const level = Math.round(Number((await readJson(request)).level))
    if (!(level >= 0 && level <= 100)) return sendJson(response, 400, { error: 'level must be 0-100' })
    const results = await Promise.allSettled(cameras.map((cam) => setLight(cam, level)))
    return sendJson(response, 200, results.map((result, i) => (result.status === 'fulfilled'
      ? { cam: cameras[i].id, ok: true, level }
      : { cam: cameras[i].id, ok: false, error: `${cameras[i].name}: ${describeFetchError(result.reason)}` })))
  }

  if ((match = route.match(/^POST \/api\/cameras\/(\d+)\/light$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    const level = Math.round(Number((await readJson(request)).level))
    if (!(level >= 0 && level <= 100)) return sendJson(response, 400, { error: 'level must be 0-100' })
    try {
      await setLight(cam, level)
      return sendJson(response, 200, { cam: cam.id, level })
    } catch (err) {
      return sendJson(response, 502, { error: `${cam.name}: ${describeFetchError(err)}` })
    }
  }

  // Picture rotation for one camera: {rotation: 0|90|180|270} (clockwise).
  if ((match = route.match(/^POST \/api\/cameras\/(\d+)\/rotation$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    const rotation = Number((await readJson(request)).rotation)
    if (![0, 90, 180, 270].includes(rotation)) return sendJson(response, 400, { error: 'rotation must be 0, 90, 180 or 270' })
    cam.rotation = rotation
    await saveCameraSettings()
    console.log(`${cam.label}: pictures rotated ${rotation} deg clockwise`)
    return sendJson(response, 200, { cam: cam.id, rotation })
  }

  // Mirror left-right (as seen on screen): {mirror: true|false}.
  if ((match = route.match(/^POST \/api\/cameras\/(\d+)\/mirror$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    cam.mirror = !!(await readJson(request)).mirror
    await saveCameraSettings()
    try {
      const { h, v } = flipFor(cam)
      await fetch(`${cameraBase(cam)}/flip?h=${h}&v=${v}`, { signal: AbortSignal.timeout(4_000) })
    } catch {
      // camera offline: the poll applies it when it comes back
    }
    return sendJson(response, 200, { cam: cam.id, mirror: cam.mirror })
  }

  // Refresh button: check every camera right now and answer with the result.
  if (route === 'POST /api/cameras/refresh') {
    await Promise.all(cameras.map((cam) => pollCamera(cam, true)))
    return sendJson(response, 200, cameras.map(publicCamera))
  }

  if (route === 'GET /api/cameras') {
    return sendJson(response, 200, cameras.map(publicCamera))
  }

  if ((match = route.match(/^POST \/api\/cameras\/(\d+)\/snap$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    try {
      return sendJson(response, 200, await snap(cam))
    } catch (error) {
      return sendJson(response, 502, { error: `${cam.name}: ${error.message}` })
    }
  }

  if (route === 'POST /api/snap-all') {
    // All cameras at the same moment, sharing one timestamp in the file names.
    const stamp = timestamp()
    // One camera at a time: on the head they sit an inch apart, and two radios
    // sending photos at once crowd each other out (2026-12-17).
    const results = []
    for (const cam of cameras) {
      try {
        results.push({ status: 'fulfilled', value: await snap(cam, stamp) })
      } catch (reason) {
        results.push({ status: 'rejected', reason })
      }
    }
    return sendJson(response, 200, results.map((result, i) => (result.status === 'fulfilled'
      ? { cam: cameras[i].id, ok: true, capture: result.value }
      : { cam: cameras[i].id, ok: false, error: `${cameras[i].name}: ${result.reason.message}` })))
  }

  if ((match = route.match(/^GET \/api\/cameras\/(\d+)\/frame$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    return liveFrame(cam, request, response)
  }

  if ((match = route.match(/^GET \/api\/cameras\/(\d+)\/stream$/))) {
    const cam = findCamera(match[1])
    if (!cam) return sendJson(response, 404, { error: `No camera ${match[1]}` })
    return proxyStream(cam, request, response)
  }

  if (route === 'GET /api/captures') {
    const limit = Math.min(Number(url.searchParams.get('limit')) || 60, 500)
    return sendJson(response, 200, await listCaptures(limit))
  }

  if ((match = route.match(/^GET \/captures\/([^/]+)$/))) {
    const file = decodeURIComponent(match[1])
    if (!CAPTURE_NAME.test(file)) return sendJson(response, 400, { error: 'Bad file name' })
    const filePath = path.join(CAPTURE_DIR, file)
    if (!fs.existsSync(filePath)) return sendJson(response, 404, { error: 'No such capture' })
    response.writeHead(200, { 'Content-Type': 'image/jpeg', 'Cache-Control': 'max-age=31536000, immutable' })
    return fs.createReadStream(filePath).pipe(response)
  }

  sendJson(response, 404, { error: 'Not found' })
}

http.createServer((request, response) => {
  handle(request, response).catch((error) => {
    console.error('Request failed:', error)
    if (!response.headersSent) sendJson(response, 500, { error: error.message })
    else response.end()
  })
}).listen(PORT, '127.0.0.1')

cameras.forEach((cam) => pollCamera(cam))
pollCarriage()
startPrinterPolls()
loadLastScans().catch((error) => console.warn('Could not read old scans:', error.message))
console.log(`Backend running at http://127.0.0.1:${PORT}`)
console.log(`Cameras: ${cameras.map((cam) => `${cam.label} (${cam.name}) at ${cam.host}`).join(', ')}`)
console.log(
  CARRIAGE_VIA_CAM_A
    ? `Carriage: through ${carriageCam()?.label ?? `camera ${CARRIAGE_CAM}`}${camAAuth ? ' (with password)' : ''}`
    : 'Carriage: Bluetooth from the page only (camera data wires not used)',
)
console.log(`Photos are saved in ${CAPTURE_DIR}`)
