import { useCallback, useEffect, useRef, useState } from 'react'
import { type CarriageStat, type LogLine, STEPS_PER_MM } from './carriageApi'
import { bleLink, bleSupported, mergeStat, parseStat, statComplete } from './nanoBle'
import { type Camera, getCameras } from './cameraApi'
import LiveView from './LiveView'
import './CarriagePanel.css'

const JOGS_MM = [-100, -10, -1, 1, 10, 100]
const ARM_FULL = 190 // slider position meaning "Full" (sv 0, no limit)
const armSpeedLabel = (v: number | null) => (v === null ? '–' : v >= ARM_FULL ? 'Full' : `${v}°/s`)
const DEFAULT_RAIL_MM = 2000 // until "Find right end" has measured it
const PREVIEW_MS = 120_000 // the preview turns itself off after 2 minutes
const BLE_POLL_MS = 1000 // status request over Bluetooth
const BLE_POLL_MOVING_MS = 1000 // each status reply is ~10 radio writes; fewer keeps the motor smooth

type Message = { text: string; kind: 'ok' | 'error' }

function CarriagePanel({
  fps,
  onLiveCam,
  refreshKey = 0,
}: {
  fps: number
  onLiveCam?: (id: number | null) => void
  refreshKey?: number
}) {
  const [message, setMessage] = useState<Message | null>(null)
  const [log, setLog] = useState<LogLine[]>([])
  // Speed slider: the value you picked stays on screen until the Nano's STAT
  // reports it (during a move the Nano keeps "v" until the move ends, so the
  // old value used to come back in the meantime).
  const [speedMm, setSpeedMm] = useState<number | null>(null)
  const speedTimer = useRef<ReturnType<typeof setTimeout> | null>(null)
  const speedSentAt = useRef(0)
  // Left/Right toggle: click once to start, click the same button (or Stop)
  // to stop. Which way it was started, and when.
  const [going, setGoing] = useState<'left' | 'right' | null>(null)
  const goingAt = useRef(0)
  const [armSpeed, setArmSpeed] = useState<number | null>(null)
  const [hoverMm, setHoverMm] = useState<number | null>(null)
  // Rail length in steps: learned from "Find right end" (the Nano reports the
  // right switch position), kept in the browser. Until then a guess.
  const [railSteps, setRailSteps] = useState(() => Number(localStorage.getItem('railSteps')) || DEFAULT_RAIL_MM * STEPS_PER_MM)
  const [arm, setArm] = useState<number | null>(null) // slider value while dragging

  // Live preview beside the controls, so you can drive and watch at once.
  const [cams, setCams] = useState<Camera[]>([])
  const [previewCam, setPreviewCam] = useState(1)
  const [preview, setPreview] = useState(false)
  useEffect(() => {
    let stopped = false
    const load = () => getCameras().then((list) => !stopped && setCams(list), () => {})
    load()
    const t = setInterval(load, 10_000)
    return () => {
      stopped = true
      clearInterval(t)
    }
  }, [refreshKey])
  useEffect(() => {
    if (!preview) return
    const t = setTimeout(() => setPreview(false), PREVIEW_MS)
    return () => clearTimeout(t)
  }, [preview, previewCam])
  const shownCam = cams.find((c) => c.id === previewCam)
  const liveId = preview && shownCam ? shownCam.id : null
  useEffect(() => {
    onLiveCam?.(liveId)
  }, [liveId, onLiveCam])
  useEffect(() => () => onLiveCam?.(null), [onLiveCam]) // panel gone: nothing live

  // Optional direct Bluetooth link to the Nano (shared with the printer
  // cards, see nanoBle.ts). Commands and status go only over
  // Bluetooth; the camera data wires to the Nano are not used.
  const [bleState, setBleState] = useState<'off' | 'connecting' | 'on'>('off')
  const [bleStat, setBleStat] = useState<CarriageStat | null>(null)
  const [bleStatAt, setBleStatAt] = useState(0) // when the last good STAT arrived
  const [now, setNow] = useState(() => Date.now())
  useEffect(() => {
    const t = setInterval(() => setNow(Date.now()), 1000)
    return () => clearInterval(t)
  }, [])
  const bleLive = bleState === 'on' && !!bleStat
  // No false "moving": a STAT older than 4 s says nothing about now (the
  // Nano's answers can get cut during a long move and thrown away).
  const statFresh = now - bleStatAt < 4000

  const stat = bleLive ? bleStat : null
  const moving = stat?.mv === 1 && statFresh
  const homed = stat?.homed === 1
  const linkOk = bleLive

  // A Left/Right move that ended by itself (limit switch): buttons back to normal.
  useEffect(() => {
    if (going && stat && stat.mv === 0 && Date.now() - goingAt.current > 2500) setGoing(null)
  }, [stat, going])

  // The Nano now reports the speed that was picked: stop overriding it.
  // Give up after 20 s if it never does (e.g. Bluetooth dropped), but not
  // while a move is still running.
  useEffect(() => {
    if (speedMm === null || !stat) return
    if (Math.round(stat.vmax / STEPS_PER_MM) === speedMm) setSpeedMm(null)
    else if (!moving && Date.now() - speedSentAt.current > 20_000) setSpeedMm(null)
  }, [stat, speedMm, moving])

  // Adds Nano lines to the message box; a STAT line only when it changed.
  const addLog = useCallback((lines: LogLine[]) => {
    if (!lines.length) return
    for (const line of lines) {
      // "HOME right done: pos=123456 steps" -> the right end of the rail.
      const m = /HOME right done: pos=(\d+)/.exec(line.text)
      if (m && Number(m[1]) > 0) {
        setRailSteps(Number(m[1]))
        localStorage.setItem('railSteps', m[1])
      }
    }
    setLog((old) => {
      const out = [...old]
      for (const line of lines) {
        if (line.text.startsWith('STAT ')) {
          const prevStat = [...out].reverse().find((l) => l.text.startsWith('STAT '))
          if (prevStat && prevStat.text === line.text) continue
        }
        out.push(line)
      }
      return out.slice(-40)
    })
  }, [])

  // Follow the shared Bluetooth link: its state and the Nano's lines.
  useEffect(() => {
    const offState = bleLink.onState(() => {
      const state = bleLink.connected ? 'on' : bleLink.connecting ? 'connecting' : 'off'
      setBleState((old) => {
        if (old === 'on' && state === 'off')
          setMessage({ kind: 'error', text: 'Bluetooth disconnected: back to Wi-Fi through Cam A' })
        return state
      })
      if (!bleLink.connected) setBleStat(null)
    })
    const offLine = bleLink.onLine((line) => {
      const parsed = parseStat(line)
      if (parsed) {
        setBleStat((old) => mergeStat(old, parsed))
        if (statComplete(parsed)) setBleStatAt(Date.now())
      }
      addLog([{ n: -1, t: Date.now(), text: `[BT] ${line}` }])
    })
    return () => {
      offState()
      offLine()
    }
  }, [addLog])

  async function toggleBluetooth() {
    if (bleLink.connected) {
      bleLink.disconnect()
      return
    }
    try {
      await bleLink.connect()
      setMessage({ kind: 'ok', text: 'Bluetooth connected to the Nano' })
    } catch (error) {
      const text = (error as Error).message
      if (!/cancel/i.test(text)) setMessage({ kind: 'error', text: `Bluetooth: ${text}` })
    }
  }

  // Status over Bluetooth: keep asking the Nano for a STAT line (every second,
  // faster while moving), whether or not the last answer arrived.
  const [bleWriteError, setBleWriteError] = useState<string | null>(null)
  useEffect(() => {
    if (bleState !== 'on') return
    const ask = () =>
      // A Scan drive is running: stay quiet (status requests during a long
      // move overflow the Nano's Bluetooth queue and cut the answers).
      bleLink.quiet ? undefined : bleLink.send('p').then(
        () => setBleWriteError(null),
        (error) => setBleWriteError((error as Error).message),
      )
    ask()
    const t = setInterval(ask, moving ? BLE_POLL_MOVING_MS : BLE_POLL_MS)
    return () => clearInterval(t)
  }, [bleState, moving])

  // Status poll: faster while the carriage moves.
  // The carriage is driven over Bluetooth only (2026-12-17): the camera data
  // wires to the Nano are not used, so there is no Wi-Fi status to poll.

  async function run(cmd: string, label = cmd) {
    try {
      if (!bleLink.connected) throw new Error('Connect Bluetooth first')
      await bleLink.send(cmd)
      setMessage({ kind: 'ok', text: `Sent: ${label}` })
    } catch (error) {
      setMessage({ kind: 'error', text: (error as Error).message })
    }
  }

  async function stop() {
    try {
      if (!bleLink.connected) throw new Error('Not connected: Connect Bluetooth first')
      await bleLink.send('!')
      setMessage({ kind: 'ok', text: 'STOP sent' })
    } catch (error) {
      setMessage({ kind: 'error', text: (error as Error).message })
    }
  }

  // Speed slider: sends the new speed 0.3 s after you stop moving it.
  function pickSpeed(mm: number) {
    setSpeedMm(mm)
    if (speedTimer.current) clearTimeout(speedTimer.current)
    speedTimer.current = setTimeout(() => {
      speedSentAt.current = Date.now()
      run(`v ${mm * STEPS_PER_MM}`, moving ? `speed ${mm} mm/s (starts after this move)` : `speed ${mm} mm/s`)
    }, 300)
  }

  function toggleGo(dir: 'left' | 'right') {
    if (going === dir) {
      setGoing(null)
      stop()
      return
    }
    if (!canDrive || moving || going) return
    setGoing(dir)
    goingAt.current = Date.now()
    run(dir === 'left' ? 'c -1' : 'c', dir === 'left' ? 'moving left (click again to stop)' : 'moving right (click again to stop)')
  }

  function sendArmSpeed() {
    if (armSpeed !== null) {
      const sv = armSpeed >= ARM_FULL ? 0 : armSpeed
      run(`sv ${sv}`, `arm speed ${armSpeedLabel(armSpeed)}`)
    }
    setArmSpeed(null)
  }

  // Click on the rail line: go to that spot (0 = left switch).
  function clickRail(e: React.MouseEvent<HTMLDivElement>) {
    if (!canDrive || moving || !homed) return
    const box = e.currentTarget.getBoundingClientRect()
    const frac = Math.min(1, Math.max(0, (e.clientX - box.left) / box.width))
    const steps = Math.round(frac * railSteps)
    run(`g ${steps}`, `go to ${(steps / STEPS_PER_MM).toFixed(0)} mm`)
  }

  function hoverRail(e: React.MouseEvent<HTMLDivElement>) {
    const box = e.currentTarget.getBoundingClientRect()
    const frac = Math.min(1, Math.max(0, (e.clientX - box.left) / box.width))
    setHoverMm(Math.round((frac * railSteps) / STEPS_PER_MM))
  }

  const canDrive = linkOk
  const armShown = arm ?? (stat ? Math.round(stat.sa) : 0)
  const light = (on: boolean) => `status-light status-light--${on ? 'online' : 'offline'}`

  return (
    <section className="carriage">
      <div className="carriage__header">
        <h2>Carriage</h2>
        <button className="carriage__stop" onClick={stop} title="Stops the carriage and the arm">
          STOP
        </button>
        {bleSupported() && (
          <button
            className={bleState === 'on' ? 'carriage__bt carriage__bt--on' : 'carriage__bt'}
            onClick={toggleBluetooth}
            disabled={bleState === 'connecting'}
            title="Drive the carriage: the page talks to the Nano over Bluetooth"
          >
            {bleState === 'on' ? 'Bluetooth on · disconnect' : bleState === 'connecting' ? 'Connecting…' : 'Connect Bluetooth'}
          </button>
        )}
        {message && <span className={`carriage__msg carriage__msg--${message.kind}`}>{message.text}</span>}
      </div>

      {bleState === 'on' && !bleStat && (
        <p className="carriage__alert">
          Bluetooth is connected, waiting for the Nano's status…
          {bleWriteError ? ` (sending failed: ${bleWriteError})` : ''} If nothing comes within a few seconds, press
          Disconnect, power-cycle the Nano and connect again.
        </p>
      )}
      {bleState === 'off' && (
        <p className="carriage__alert">
          Press <strong>Connect Bluetooth</strong> and pick "VCarriage" to drive the carriage (Chrome or Edge).
        </p>
      )}
      {linkOk && !homed && (
        <p className="carriage__alert">
          Not homed yet. Press <strong>Home</strong> first: Go to and printer scans need position 0 at the left switch.
        </p>
      )}

      <div className="carriage__stats">
        <span><span className={light(linkOk)} /> {linkOk ? 'Connected' : 'Not connected'}</span>
        <span>Position <strong>{stat ? (stat.pos / STEPS_PER_MM).toFixed(1) : '–'} mm</strong></span>
        <span>Homed <strong>{stat ? (homed ? 'yes' : 'no') : '–'}</strong></span>
        <span>Arm <strong>{stat ? `${Math.round(stat.sa)}°` : '–'}</strong></span>
        <span>Switches <strong>L {stat?.limL ? 'pressed' : 'open'} · R {stat?.limR ? 'pressed' : 'open'}</strong></span>
        <span>
          {moving ? (
            <strong className="carriage__moving">Moving…</strong>
          ) : bleLive && !statFresh ? (
            `No clean status for ${Math.round((now - bleStatAt) / 1000)} s`
          ) : (
            'Stopped'
          )}
        </span>
      </div>

      <div className="carriage__controls">
        <div className="carriage__group carriage__preview">
          <h3>Preview</h3>
          <div className="carriage__row">
            <select value={previewCam} onChange={(e) => setPreviewCam(Number(e.target.value))} aria-label="Camera to preview">
              {(cams.length ? cams : [{ id: 1, label: 'Cam A', online: false } as Camera]).map((c) => (
                <option key={c.id} value={c.id}>
                  {c.label}
                  {c.online ? '' : ' (offline)'}
                </option>
              ))}
            </select>
            <button
              className={preview ? 'carriage__bt carriage__bt--on' : 'carriage__bt'}
              onClick={() => setPreview((v) => !v)}
              disabled={!preview && !shownCam?.online}
              title="Live picture while you drive; turns itself off after 2 minutes"
            >
              {preview ? 'Stop preview' : 'Live preview (2 min)'}
            </button>
          </div>
          <div className="carriage__preview-box">
            {preview && shownCam ? (
              <LiveView key={refreshKey} id={shownCam.id} name={shownCam.name} rotation={shownCam.rotation ?? 0} fps={fps} />
            ) : (
              <span className="carriage__preview-empty">Preview off</span>
            )}
          </div>
        </div>

        <div className="carriage__group">
          <h3>Rail</h3>
          <div className="carriage__row">
            <button className="carriage__primary" onClick={() => run('hl', 'home left')} disabled={!canDrive || moving}>
              Home
            </button>
            <button
              onClick={() => run('hr', 'find right end')}
              disabled={!canDrive || moving}
              title="Drives right to the switch and remembers where the rail ends"
            >
              Find right end
            </button>
          </div>

          {/* Click anywhere on the line to drive there. Left end = home (0). */}
          <div
            className={`carriage__rail${canDrive && homed && !moving ? ' carriage__rail--live' : ''}`}
            onClick={clickRail}
            onMouseMove={hoverRail}
            onMouseLeave={() => setHoverMm(null)}
            title={homed ? 'Click to drive the carriage there' : 'Home first'}
          >
            <div className="carriage__rail-track" />
            {stat && (
              <div
                className="carriage__rail-car"
                style={{ left: `${Math.min(100, Math.max(0, (stat.pos / railSteps) * 100))}%` }}
              />
            )}
            {hoverMm !== null && homed && <span className="carriage__rail-hover">{hoverMm} mm</span>}
          </div>
          <div className="carriage__rail-labels">
            <span>Home (0)</span>
            <span>{Math.round(railSteps / STEPS_PER_MM)} mm (right end)</span>
          </div>

          <div className="carriage__row">
            <button
              className={going === 'left' ? 'carriage__hold--on' : undefined}
              onClick={() => toggleGo('left')}
              disabled={!canDrive || ((moving || going !== null) && going !== 'left')}
            >
              {going === 'left' ? '■ Stop' : '◀◀ Left'}
            </button>
            <button className="carriage__stop-small" onClick={() => { setGoing(null); stop() }} disabled={!moving && !going}>
              Stop
            </button>
            <button
              className={going === 'right' ? 'carriage__hold--on' : undefined}
              onClick={() => toggleGo('right')}
              disabled={!canDrive || ((moving || going !== null) && going !== 'right')}
            >
              {going === 'right' ? '■ Stop' : 'Right ▶▶'}
            </button>
            <span className="carriage__hint">click to start, click again to stop (stops at a limit switch too)</span>
          </div>

          <div className="carriage__row">
            {JOGS_MM.map((mm) => (
              <button
                key={mm}
                onClick={() => run(`m ${mm * STEPS_PER_MM}`, `jog ${mm > 0 ? '+' : ''}${mm} mm`)}
                disabled={!canDrive || moving}
              >
                {mm > 0 ? `+${mm}` : mm}
              </button>
            ))}
            <span className="carriage__hint">mm</span>
          </div>

          <div className="carriage__row">
            <span className="carriage__hint">Speed</span>
            <input
              className="carriage__slider"
              type="range"
              min="1"
              max="100"
              value={speedMm ?? (stat ? Math.round(stat.vmax / STEPS_PER_MM) : 25)}
              disabled={!canDrive}
              onChange={(e) => pickSpeed(Number(e.target.value))}
            />
            <strong>{speedMm ?? (stat ? Math.round(stat.vmax / STEPS_PER_MM) : '–')} mm/s</strong>
          </div>
        </div>

        <div className="carriage__group">
          <h3>Arm</h3>
          <div className="carriage__row">
            <input
              className="carriage__slider"
              type="range"
              min="0"
              max="180"
              value={armShown}
              disabled={!canDrive}
              onChange={(e) => setArm(Number(e.target.value))}
              onPointerUp={() => {
                if (arm !== null) run(`s ${arm}`, `arm ${arm}°`)
                setArm(null)
              }}
              onKeyUp={() => {
                if (arm !== null) run(`s ${arm}`, `arm ${arm}°`)
                setArm(null)
              }}
            />
            <strong>{armShown}°</strong>
          </div>
          <div className="carriage__row">
            {[0, 45, 90, 135, 180].map((deg) => (
              <button key={deg} onClick={() => run(`s ${deg}`, `arm ${deg}°`)} disabled={!canDrive}>
                {deg}°
              </button>
            ))}
          </div>
          <div className="carriage__row">
            <span className="carriage__hint">Speed</span>
            {/* Far right = "Full" (sv 0: no speed limit, the servo's own speed).
                Full is the default: the arm stutters going down when slowed
                (gravity pulls it ahead of each small step), 2026-12-17. */}
            <input
              className="carriage__slider"
              type="range"
              min="10"
              max={ARM_FULL}
              step="10"
              value={armSpeed ?? (stat ? (stat.sv === 0 ? ARM_FULL : stat.sv) : ARM_FULL)}
              disabled={!canDrive}
              onChange={(e) => setArmSpeed(Number(e.target.value))}
              onPointerUp={sendArmSpeed}
              onKeyUp={sendArmSpeed}
            />
            <strong>{armSpeedLabel(armSpeed ?? (stat ? (stat.sv === 0 ? ARM_FULL : stat.sv) : null))}</strong>
          </div>
        </div>
      </div>

      <h3 className="carriage__log-title">Nano messages</h3>
      <pre className="carriage__log">
        {log.length ? log.map((l) => l.text).join('\n') : 'Nothing yet.'}
      </pre>
    </section>
  )
}

export default CarriagePanel
