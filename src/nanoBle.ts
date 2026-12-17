// Direct Bluetooth link from this page to the Nano (2026-12-17).
//
// The normal path is page -> backend -> Cam A (Wi-Fi) -> Nano (wire). When the
// Wi-Fi to Cam A is slow, the page can talk to the Nano itself over Bluetooth
// Low Energy instead. The Nano already runs a "Nordic UART" service called
// "VCarriage" (the same one the old VCarriageGUI uses): we write command lines
// to RX and get its reply lines as notifications on TX.
//
// Works in Chrome and Edge (Web Bluetooth), on http://localhost or https.
import type { CarriageStat } from './carriageApi'

const SERVICE = '6e400001-b5a3-f393-e0a9-e50e24dcca9e'
const RX = '6e400002-b5a3-f393-e0a9-e50e24dcca9e' // we write here
const TX = '6e400003-b5a3-f393-e0a9-e50e24dcca9e' // Nano notifies here
const CHUNK = 20 // the Nano's characteristic holds 20 bytes

// Just the bits of the Web Bluetooth API we use (TypeScript's DOM types
// don't include it).
type Char = {
  writeValueWithoutResponse?: (data: BufferSource) => Promise<void>
  writeValueWithResponse?: (data: BufferSource) => Promise<void>
  writeValue: (data: BufferSource) => Promise<void>
  startNotifications: () => Promise<Char>
  addEventListener: (type: string, fn: (e: Event) => void) => void
  value?: DataView
}
type Device = {
  name?: string
  gatt?: {
    connected: boolean
    connect: () => Promise<{ getPrimaryService: (uuid: string) => Promise<{ getCharacteristic: (uuid: string) => Promise<Char> }> }>
    disconnect: () => void
  }
  addEventListener: (type: string, fn: () => void) => void
}
type BluetoothNav = { bluetooth?: { requestDevice: (opts: object) => Promise<Device> } }

export const bleSupported = () => !!(navigator as unknown as BluetoothNav).bluetooth

// "STAT pos=0 vmax=2000 ..." -> { pos: 0, vmax: 2000, ... }
// Bluetooth can lose a 20-byte piece of a line, so a STAT may arrive cut or
// run into the next one. Read the last "STAT " in the line; every field before
// the last one is whole. The last field may be cut mid-number, so it is
// dropped unless the line ends with cam= (the Nano's last field). The result
// may be partial: merge it into the previous status (mergeStat).
export function parseStat(line: string): Partial<CarriageStat> | null {
  const at = line.lastIndexOf('STAT ')
  if (at < 0) return null
  const body = line.slice(at + 5).trim()
  const parts = body.split(/\s+/)
  if (!/(^|\s)cam=\d+$/.test(body)) parts.pop()
  const out: Record<string, number> = {}
  for (const part of parts) {
    const [k, v] = part.split('=')
    if (k && v !== undefined && v !== '' && Number.isFinite(Number(v))) out[k] = Number(v)
  }
  return Object.keys(out).length ? (out as Partial<CarriageStat>) : null
}

// True when a status has the fields the page decides on (position, moving,
// homed), so it counts as a fresh answer.
export const statComplete = (s: Partial<CarriageStat>) => 'pos' in s && 'mv' in s && 'homed' in s

export function mergeStat(old: CarriageStat | null, s: Partial<CarriageStat>): CarriageStat | null {
  if (!old && !statComplete(s)) return null
  return { ...(old ?? {}), ...s } as CarriageStat
}

export class NanoBle {
  private device: Device | null = null
  private rx: Char | null = null
  private partial = ''
  private queue: Promise<void> = Promise.resolve()

  private onLine: (line: string) => void
  private onClose: () => void

  constructor(onLine: (line: string) => void, onClose: () => void) {
    this.onLine = onLine
    this.onClose = onClose
  }

  get connected() {
    return !!this.device?.gatt?.connected && !!this.rx
  }

  get name() {
    return this.device?.name ?? 'VCarriage'
  }

  // Must be called from a click (the browser shows its device picker).
  async connect() {
    const bt = (navigator as unknown as BluetoothNav).bluetooth
    if (!bt) throw new Error('This browser has no Bluetooth. Use Chrome or Edge.')
    const device = await bt.requestDevice({ filters: [{ name: 'VCarriage' }], optionalServices: [SERVICE] })
    const gatt = device.gatt
    if (!gatt) throw new Error('Bluetooth device has no services')
    // Windows often drops the link a moment after connecting ("GATT Server is
    // disconnected"). Retry a few times, with a short pause before asking for
    // the services so the link has settled.
    let service: Awaited<ReturnType<Awaited<ReturnType<typeof gatt.connect>>['getPrimaryService']>> | null = null
    let lastError: unknown = null
    for (let attempt = 1; attempt <= 4 && !service; attempt++) {
      try {
        const server = await gatt.connect()
        await new Promise((r) => setTimeout(r, 300 * attempt))
        if (!gatt.connected) throw new Error('dropped right after connecting')
        service = await server.getPrimaryService(SERVICE)
      } catch (error) {
        lastError = error
        try {
          gatt.disconnect()
        } catch {
          // already gone
        }
        await new Promise((r) => setTimeout(r, 500 * attempt))
      }
    }
    if (!service)
      throw new Error(
        `couldn't connect after 4 tries (${(lastError as Error)?.message ?? lastError}). ` +
          'Close any other app or tab using the Nano over Bluetooth, power-cycle the Nano, and try again.',
      )
    this.rx = await service.getCharacteristic(RX)
    const tx = await service.getCharacteristic(TX)
    tx.addEventListener('characteristicvaluechanged', (e) => {
      const value = (e.target as unknown as Char).value
      if (!value) return
      this.partial += new TextDecoder().decode(value)
      let nl
      while ((nl = this.partial.indexOf('\n')) >= 0) {
        const line = this.partial.slice(0, nl).replace(/\r$/, '')
        this.partial = this.partial.slice(nl + 1)
        if (line) this.onLine(line)
      }
    })
    await tx.startNotifications()
    device.addEventListener('gattserverdisconnected', () => {
      this.rx = null
      this.onClose()
    })
    this.device = device
  }

  disconnect() {
    this.device?.gatt?.disconnect()
    this.rx = null
  }

  // A status request is already waiting to go out: another one adds nothing.
  private pWaiting: Promise<void> | null = null

  // Sends one command line. Writes are queued so lines never interleave.
  send(line: string): Promise<void> {
    if (line.trim() === 'p') {
      if (this.pWaiting) return this.pWaiting
      const job = this.sendNow('p').finally(() => {
        this.pWaiting = null
      })
      this.pWaiting = job
      return job
    }
    return this.sendNow(line)
  }

  private sendNow(line: string): Promise<void> {
    const job = this.queue.then(async () => {
      const rx = this.rx
      if (!rx) throw new Error('Bluetooth not connected')
      const bytes = new TextEncoder().encode(line.trim() + '\n')
      for (let i = 0; i < bytes.length; i += CHUNK) {
        const part = bytes.slice(i, i + CHUNK)
        // A write that never finishes (seen on Windows) would block every
        // later command, so give up after 3 s.
        // Confirmed writes (2026-12-17): "without response" writes can be
        // dropped silently on Windows when several go out close together.
        const write = rx.writeValueWithResponse ? rx.writeValueWithResponse(part) : rx.writeValue(part)
        await Promise.race([
          write,
          sleep(3000).then(() => {
            throw new Error('Bluetooth write got stuck: press Disconnect, then Connect Bluetooth again')
          }),
        ])
      }
    })
    this.queue = job.catch(() => {})
    return job
  }
}

// ---------------------------------------------------------------------------
// One shared Bluetooth link for the whole page, so the Carriage panel and the
// printer cards (Save position, Scan) use the same connection. With it the
// Nano needs nothing from Cam A: the cameras only take photos.
// ---------------------------------------------------------------------------
type LineListener = (line: string) => void
const lineListeners = new Set<LineListener>()
const stateListeners = new Set<() => void>()
let link: NanoBle | null = null
let latest: CarriageStat | null = null
let statSeq = 0 // +1 for every good STAT line, so waits can tell fresh from old
let quiet = false // true while Scan drives: nobody asks for status
let connecting = false

const notifyState = () => stateListeners.forEach((fn) => fn())

export const bleLink = {
  get connected() {
    return !!link?.connected
  },
  get connecting() {
    return connecting
  },
  get stat() {
    return link?.connected ? latest : null
  },
  get statSeq() {
    return statSeq
  },
  get quiet() {
    return quiet
  },
  set quiet(v: boolean) {
    quiet = v
  },
  onLine(fn: LineListener) {
    lineListeners.add(fn)
    return () => lineListeners.delete(fn)
  },
  onState(fn: () => void) {
    stateListeners.add(fn)
    return () => stateListeners.delete(fn)
  },
  async connect() {
    if (link?.connected || connecting) return
    const next = new NanoBle(
      (line) => {
        const parsed = parseStat(line)
        if (parsed) {
          latest = mergeStat(latest, parsed)
          if (statComplete(parsed)) statSeq++
        }
        lineListeners.forEach((fn) => fn(line))
      },
      () => {
        link = null
        latest = null
        notifyState()
      },
    )
    connecting = true
    notifyState()
    try {
      await next.connect()
      link = next
      next.send('p').catch(() => {})
    } finally {
      connecting = false
      notifyState()
    }
  },
  disconnect() {
    link?.disconnect()
    link = null
    latest = null
    notifyState()
  },
  send(line: string) {
    if (!link) return Promise.reject(new Error('Bluetooth not connected'))
    return link.send(line)
  },
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))

// Waits until a status that arrived AFTER this call passes test() (or throws
// after timeoutMs). Checks every 250 ms; asks the Nano for status only every
// askMs, since the panel asks too and too many requests overflow the Nano's
// Bluetooth queue during a move (lines get cut, status goes stale).
async function waitFor(
  test: (s: CarriageStat) => boolean,
  timeoutMs: number,
  what: string,
  askMs = 1500,
  askAfterMs = 0, // ask nothing before this (the carriage is still driving)
) {
  const start = Date.now()
  const end = start + timeoutMs
  const seq0 = bleLink.statSeq
  let lastAsk = 0
  let lastSeq = seq0
  let lastFresh = Date.now()
  while (Date.now() < end) {
    if (!bleLink.connected) throw new Error('Bluetooth disconnected')
    const asking = Date.now() - start >= askAfterMs
    if (asking && Date.now() - lastAsk >= askMs) {
      lastAsk = Date.now()
      bleLink.send('p').catch(() => {})
    }
    await sleep(250)
    if (bleLink.statSeq !== lastSeq || !asking) {
      lastSeq = bleLink.statSeq
      lastFresh = Date.now()
    } else if (Date.now() - lastFresh > 10_000) {
      throw new Error(`No status from the Nano for 10 s while waiting for ${what} (Bluetooth link stuck? Disconnect and reconnect)`)
    }
    const s = bleLink.stat
    if (s && bleLink.statSeq > seq0 && test(s)) return s
  }
  throw new Error(`Timed out waiting for ${what}`)
}

// Swings the arm to an angle, then drives the carriage to an absolute step position,
// over Bluetooth, and waits until both are there. Used by printer Scan.
// Returns confirmed = false when the drive time passed but the Nano's status
// never came through (Bluetooth); the carriage is then assumed to be there.
export async function bleGoTo(
  pos: number,
  armDeg: number,
  onStep: (text: string) => void = () => {},
): Promise<{ confirmed: boolean }> {
  // Start from a fresh status if one comes within 3 s; an old one can say
  // "moving" long after the carriage stopped. (A real move still running is
  // fine: the Nano stops it for the newest command.)
  let s: CarriageStat | null = await waitFor(() => true, 3000, 'status', 1000).catch(() => bleLink.stat)
  if (!s) throw new Error('No status from the Nano yet: Disconnect and Connect Bluetooth again')
  if (s.homed !== 1) {
    // Not homed yet (e.g. the Nano just restarted): home on the left first.
    onStep('Homing (not homed yet)…')
    await bleLink.send('hl')
    const t0 = Date.now()
    s = await waitFor((x) => x.mv === 0 && x.homed === 1 && Date.now() - t0 > 1500, 120_000, 'homing')
  }
  // Arm first (2026-12-17, Gregory's call): swing the head to its angle,
  // then drive the carriage.
  onStep(`Swinging the arm to ${armDeg}°…`)
  await bleLink.send(`s ${armDeg}`)
  // Arm: done when it reports the angle (sa), or at least has it as its
  // target (st) for a moment; the servo itself has no position feedback.
  const armAt = Date.now()
  await waitFor(
    (x) => Math.abs(x.sa - armDeg) < 1.5 || (Math.abs(x.st - armDeg) < 1.5 && Date.now() - armAt > 1500),
    15_000,
    `the arm to reach ${armDeg}°`,
    1000,
  ).catch(async (error: Error) => {
    // No status coming through: the arm runs at full speed, so give it time.
    if (!/^No status|^Timed out/.test(error.message)) throw error
    await sleep(Math.max(0, 2500 - (Date.now() - armAt)))
  })

  const startPos = s.pos
  // Keep the Nano's own words about a refused or stopped move ("LIMIT STOP: ...").
  let nanoSaid = ''
  const offLine = bleLink.onLine((line) => {
    if (/LIMIT STOP|STOP|refus|won't/i.test(line) && !line.startsWith('STAT ')) nanoSaid = line.trim()
  })
  onStep(`Driving to ${(pos / 80).toFixed(1)} mm…`)
  await bleLink.send(`g ${pos}`)
  const started = Date.now()
  // Done = stopped AND we know the move happened (a status showed it moving or
  // away from the start). Before 2026-12-17 a stale "stopped at the start"
  // status from before the move counted, so Scan failed with "stopped at 0 mm"
  // while the carriage was still driving.
  // How long the drive should take (distance / speed, plus speeding up and
  // slowing down). Until then the page asks nothing: the Nano sends a STAT
  // line by itself when the move ends.
  const steps = Math.abs(pos - startPos)
  const vmax = s.vmax > 0 ? s.vmax : 2000
  const acc = s.acc > 0 ? s.acc : 6000
  const travelMs = (steps / vmax + vmax / acc) * 1000 + 1000
  let sawMove = false
  bleLink.quiet = true
  let done: CarriageStat
  try {
    done = await waitFor(
      (x) => {
        if (x.mv === 1 || x.pos !== startPos) sawMove = true
        return x.mv === 0 && (x.pos === pos || sawMove || Date.now() - started > travelMs + 8000)
      },
      travelMs + 60_000,
      'the carriage',
      2000,
      travelMs,
    )
  } catch (error) {
    // Drive time is over but no status got through: assume it's there.
    if (/^No status/.test((error as Error).message) && Date.now() - started >= travelMs) {
      onStep('No status from the Nano after the drive: assuming the carriage is there')
      await sleep(600)
      return { confirmed: false }
    }
    throw error
  } finally {
    offLine()
    bleLink.quiet = false
  }
  if (done.pos !== pos) {
    const why = nanoSaid ? ` Nano says: "${nanoSaid}"` : ''
    const switches = `Switches now: L ${done.limL ? 'PRESSED' : 'open'}, R ${done.limR ? 'PRESSED' : 'open'}.`
    throw new Error(
      sawMove
        ? `Carriage stopped at ${(done.pos / 80).toFixed(1)} mm, not ${(pos / 80).toFixed(1)} mm.${why} ${switches}`
        : `The carriage did not move from ${(startPos / 80).toFixed(1)} mm.${why} ${switches}`,
    )
  }
  await sleep(600) // let the head stop swaying before the photo
  return { confirmed: true }
}
