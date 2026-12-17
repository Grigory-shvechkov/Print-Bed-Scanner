import { useCallback, useEffect, useState } from 'react'
import PrinterCard from './PrinterCard'
import { type PrinterInfo, getPrinters, photoPrinter, savePosition } from './printerApi'
import { setCameraLight } from './cameraApi'
import { bleGoTo, bleLink } from './nanoBle'
import './PrintersPanel.css'

// Camera light level (percent) during a Scan.
const SCAN_LIGHT = 50

const POLL_MS = 10_000

type Message = { text: string; kind: 'ok' | 'error' }

const cardStatus = (p: PrinterInfo) =>
  p.status === 'online' ? 'online' : p.status === 'offline' ? 'offline' : 'error'

function minutes(seconds: number | null) {
  if (seconds == null) return null
  const m = Math.round(seconds / 60)
  return m >= 60 ? `${Math.floor(m / 60)} h ${m % 60} min` : `${m} min`
}

function PrintersPanel({ refreshKey = 0 }: { refreshKey?: number }) {
  const [printers, setPrinters] = useState<PrinterInfo[] | null>(null)
  const [error, setError] = useState<string | null>(null)
  const [busy, setBusy] = useState<string | null>(null) // printer name being saved or scanned
  const [messages, setMessages] = useState<Record<string, Message>>({})
  const [camFor, setCamFor] = useState<Record<string, number>>({})

  const refresh = useCallback(async () => {
    try {
      setPrinters(await getPrinters())
      setError(null)
    } catch (e) {
      setError((e as Error).message)
    }
  }, [])

  useEffect(() => {
    let stopped = false
    let timer: ReturnType<typeof setTimeout>
    async function poll() {
      await refresh()
      if (!stopped) timer = setTimeout(poll, POLL_MS)
    }
    poll()
    return () => {
      stopped = true
      clearTimeout(timer)
    }
  }, [refresh, refreshKey])

  async function act(name: string, action: () => Promise<string>) {
    setBusy(name)
    try {
      setMessages((m) => ({ ...m, [name]: { kind: 'ok', text: 'Working…' } }))
      const text = await action()
      setMessages((m) => ({ ...m, [name]: { kind: 'ok', text } }))
    } catch (e) {
      setMessages((m) => ({ ...m, [name]: { kind: 'error', text: (e as Error).message } }))
    } finally {
      setBusy(null)
      refresh()
    }
  }

  return (
    <section className="printers">
      <h2>Printers</h2>
      {error && <p className="printers__alert">{error}</p>}
      <div className="printers__grid">
        {printers?.map((p) => {
          const cam = camFor[p.name] ?? p.position?.cam ?? 1
          const progress = p.job?.progress
          const left = minutes(p.job?.timeRemaining ?? null)
          const message = messages[p.name]
          return (
            <PrinterCard
              key={p.name}
              name={p.name}
              status={cardStatus(p)}
              statusText={p.status === 'online' && p.state ? p.state.toLowerCase() : p.status}
              isPrinting={p.isPrinting}
              imageUrl={p.lastScan?.url}
              // Cam B hangs upside down on the head: turn its snapshots the
              // right way up on the card (screen only; the saved file is as taken).
              imageRotate={p.lastScan?.cam === 2 ? 180 : 0}
              details={
                <>
                  <p>{p.model} · <code>{p.ip}</code></p>
                  {p.isPrinting && progress != null && (
                    <p>Progress: {Math.round(progress)}%{left ? ` · ${left} left` : ''}</p>
                  )}
                  {p.temps && p.temps.nozzle != null && (
                    <p>Nozzle {Math.round(p.temps.nozzle)}°C · Bed {Math.round(p.temps.bed ?? 0)}°C</p>
                  )}
                  <p>
                    {p.position
                      ? `Spot: ${p.position.mm} mm, arm ${p.position.armDeg}°, ${p.position.cam === 1 ? 'Cam A' : 'Cam B'}`
                      : 'Spot: not saved yet'}
                  </p>
                  {p.lastScan && <p>Last scan: {new Date(p.lastScan.takenAt).toLocaleString()}</p>}
                </>
              }
            >
              <select
                value={cam}
                onChange={(e) => setCamFor((c) => ({ ...c, [p.name]: Number(e.target.value) }))}
                aria-label="Camera that looks at this printer"
              >
                <option value={1}>Cam A</option>
                <option value={2}>Cam B</option>
              </select>
              <button
                onClick={() => act(p.name, async () => {
                  // Over Bluetooth the page reads the position from the Nano
                  // itself; otherwise the backend asks it through Cam A.
                  if (!bleLink.connected) throw new Error('Connect Bluetooth first (Carriage panel)')
                  let at: { pos: number; armDeg: number } | undefined
                  {
                    await bleLink.send('p')
                    await new Promise((r) => setTimeout(r, 500))
                    const s = bleLink.stat
                    if (!s) throw new Error('No status from the Nano over Bluetooth yet')
                    if (s.homed !== 1) throw new Error('Home the carriage first (Home button)')
                    if (s.mv === 1) throw new Error('Wait until the carriage has stopped')
                    at = { pos: s.pos, armDeg: Math.round(s.sa) }
                  }
                  const saved = await savePosition(p.name, cam, at)
                  return `Saved: ${saved.position?.mm} mm, arm ${saved.position?.armDeg}°${at ? ' (Bluetooth)' : ''}`
                })}
                disabled={busy !== null}
                title="Remembers where the carriage and arm are now, for this printer"
              >
                Save carriage position here
              </button>
              <button
                className="printer-card__primary"
                onClick={() => act(p.name, async () => {
                  if (!bleLink.connected) throw new Error('Connect Bluetooth first (Carriage panel)')
                  if (!p.position) throw new Error('Save a position first')
                  const camId = p.position.cam
                  const step = (text: string) => setMessages((m) => ({ ...m, [p.name]: { kind: 'ok', text } }))
                  // Arm, then carriage, over Bluetooth.
                  const { confirmed } = await bleGoTo(p.position.pos, p.position.armDeg, step)
                  // Light on just for the photo, then off.
                  step('Taking the photo…')
                  let lightNote = confirmed ? '' : ' (position not confirmed by the Nano)'
                  try {
                    await setCameraLight(camId, SCAN_LIGHT)
                    await new Promise((r) => setTimeout(r, 500)) // let the camera adjust to the light
                  } catch (e) {
                    lightNote += ` (light didn't turn on: ${(e as Error).message})`
                  }
                  try {
                    const result = await photoPrinter(p.name)
                    return `Saved ${result.capture.file}${lightNote}`
                  } finally {
                    setCameraLight(camId, 0).catch(() => {})
                  }
                })}
                disabled={busy !== null || !p.position}
                title={p.position ? 'Drives to the saved spot and takes a photo' : 'Save a position first'}
              >
                {busy === p.name ? 'Working…' : 'Scan'}
              </button>
              {message && <p className={`printer-card__msg printer-card__msg--${message.kind}`}>{message.text}</p>}
            </PrinterCard>
          )
        })}
      </div>
    </section>
  )
}

export default PrintersPanel
