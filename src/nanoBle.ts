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
export function parseStat(line: string): CarriageStat | null {
  if (!line.startsWith('STAT ')) return null
  const out: Record<string, number> = {}
  for (const part of line.slice(5).trim().split(/\s+/)) {
    const [k, v] = part.split('=')
    if (k && v !== undefined && Number.isFinite(Number(v))) out[k] = Number(v)
  }
  return out as CarriageStat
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

  // Sends one command line. Writes are queued so lines never interleave.
  send(line: string): Promise<void> {
    const job = this.queue.then(async () => {
      const rx = this.rx
      if (!rx) throw new Error('Bluetooth not connected')
      const bytes = new TextEncoder().encode(line.trim() + '\n')
      for (let i = 0; i < bytes.length; i += CHUNK) {
        const part = bytes.slice(i, i + CHUNK)
        if (rx.writeValueWithoutResponse) await rx.writeValueWithoutResponse(part)
        else await rx.writeValue(part)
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
        if (parsed) latest = parsed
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

// Asks the Nano for status until test() passes (or throws after timeoutMs).
async function waitFor(test: (s: CarriageStat) => boolean, timeoutMs: number, what: string) {
  const end = Date.now() + timeoutMs
  while (Date.now() < end) {
    await bleLink.send('p').catch(() => {})
    await sleep(400)
    const s = bleLink.stat
    if (s && test(s)) return s
  }
  throw new Error(`Timed out waiting for ${what}`)
}

// Drives the carriage to an absolute step position and the arm to an angle,
// over Bluetooth, and waits until both are there. Used by printer Scan.
export async function bleGoTo(pos: number, armDeg: number) {
  const s = bleLink.stat
  if (!s) throw new Error('No status from the Nano yet')
  if (s.homed !== 1) throw new Error('Home the carriage first (Home button)')
  if (s.mv === 1) throw new Error('The carriage is already moving')
  await bleLink.send(`g ${pos}`)
  const started = Date.now()
  const done = await waitFor((x) => x.mv === 0 && (x.pos === pos || Date.now() - started > 1500), 120_000, 'the carriage')
  if (done.pos !== pos) throw new Error(`Carriage stopped at ${(done.pos / 80).toFixed(1)} mm (a limit switch?)`)
  await bleLink.send(`s ${armDeg}`)
  await waitFor((x) => Math.abs(x.sa - armDeg) < 1.5, 10_000, 'the arm')
  await sleep(600) // let the arm settle before the photo
}
