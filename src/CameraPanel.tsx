import { useCallback, useEffect, useState } from 'react'
import {
  type Camera,
  type Capture,
  getCameras,
  getCaptures,
  setAllLights,
  setCameraLight,
  setCameraMirror,
  setCameraRotation,
  snapAll,
  snapCamera,
} from './cameraApi'
import './CameraPanel.css'

type Message = { text: string; kind: 'ok' | 'error' }

const POLL_MS = 3000

// Each page load starts with a clean slate: only photos taken since the page
// was opened are shown. The files themselves stay in the captures folder.
const PAGE_OPENED = Date.now()
const sinceOpened = (list: Capture[]) => list.filter((c) => c.takenAt >= PAGE_OPENED - 1000)

function CameraPanel({ liveCam = null, refreshKey = 0 }: { liveCam?: number | null; refreshKey?: number }) {
  const [cameras, setCameras] = useState<Camera[] | null>(null)
  const [captures, setCaptures] = useState<Capture[]>([])
  // Snapshots only on these cards (2026-12-17): the one live preview is in
  // the Carriage panel, one camera at a time, to keep Cam A's Wi-Fi quiet.
  const [backendError, setBackendError] = useState<string | null>(null)
  const [busy, setBusy] = useState<Record<string, boolean>>({})
  const [messages, setMessages] = useState<Record<string, Message>>({})

  const refreshCaptures = useCallback(async () => {
    try {
      setCaptures(sinceOpened(await getCaptures()))
    } catch {
      // the camera poll below already shows the backend error
    }
  }, [])

  // Camera status every few seconds; saved photos once at the start.
  useEffect(() => {
    let stopped = false
    let timer: ReturnType<typeof setTimeout>
    async function poll() {
      try {
        const list = await getCameras()
        if (!stopped) {
          setCameras(list)
          setBackendError(null)
        }
      } catch (error) {
        if (!stopped) setBackendError((error as Error).message)
      }
      if (!stopped) timer = setTimeout(poll, POLL_MS)
    }
    poll()
    getCaptures().then((list) => !stopped && setCaptures(sinceOpened(list)), () => {})
    return () => {
      stopped = true
      clearTimeout(timer)
    }
  }, [refreshKey])

  const setMessage = (key: string, message: Message) =>
    setMessages((m) => ({ ...m, [key]: message }))

  async function run(key: string, action: () => Promise<void>) {
    setBusy((b) => ({ ...b, [key]: true }))
    try {
      await action()
    } finally {
      setBusy((b) => ({ ...b, [key]: false }))
      refreshCaptures()
    }
  }

  const snapOne = (cam: Camera) =>
    run(String(cam.id), async () => {
      try {
        const capture = await snapCamera(cam.id)
        setMessage(String(cam.id), { kind: 'ok', text: `Saved ${capture.file}` })
      } catch (error) {
        setMessage(String(cam.id), { kind: 'error', text: (error as Error).message })
      }
    })

  const snapBoth = () =>
    run('all', async () => {
      try {
        const results = await snapAll()
        for (const result of results) {
          setMessage(String(result.cam), result.ok
            ? { kind: 'ok', text: `Saved ${result.capture.file}` }
            : { kind: 'error', text: result.error })
        }
        const saved = results.filter((r) => r.ok).length
        setMessage('all', {
          kind: saved === results.length ? 'ok' : 'error',
          text: `${saved} of ${results.length} cameras saved a photo`,
        })
      } catch (error) {
        setMessage('all', { kind: 'error', text: (error as Error).message })
      }
    })

  const setLight = (cam: Camera, level: number) =>
    run(`light${cam.id}`, async () => {
      try {
        await setCameraLight(cam.id, level)
        setMessage(String(cam.id), { kind: 'ok', text: `Light ${level}%` })
      } catch (error) {
        setMessage(String(cam.id), { kind: 'error', text: (error as Error).message })
      }
    })

  // Turns this camera's picture another 90 degrees clockwise: photos at
  // once, photos saved from now on.
  const rotate = (cam: Camera) =>
    run(`rotate${cam.id}`, async () => {
      const next = ((cam.rotation ?? 0) + 90) % 360
      try {
        await setCameraRotation(cam.id, next)
        setCameras((list) => list && list.map((c) => (c.id === cam.id ? { ...c, rotation: next } : c)))
        setMessage(String(cam.id), { kind: 'ok', text: `Turned ${next}° (new photos)` })
      } catch (error) {
        setMessage(String(cam.id), { kind: 'error', text: (error as Error).message })
      }
    })

  // Mirror left-right (done on the camera chip: live view and photos).
  const mirror = (cam: Camera) =>
    run(`mirror${cam.id}`, async () => {
      const next = !cam.mirror
      try {
        await setCameraMirror(cam.id, next)
        setCameras((list) => list && list.map((c) => (c.id === cam.id ? { ...c, mirror: next } : c)))
        setMessage(String(cam.id), { kind: 'ok', text: next ? 'Mirrored left-right' : 'Mirror off' })
      } catch (error) {
        setMessage(String(cam.id), { kind: 'error', text: (error as Error).message })
      }
    })

  const setBothLights = (level: number) =>
    run('lights', async () => {
      try {
        const results = await setAllLights(level)
        const ok = results.filter((r) => r.ok).length
        const failed = results.filter((r) => !r.ok).map((r) => (r.ok ? '' : r.error))
        setMessage('lights', {
          kind: ok === results.length ? 'ok' : 'error',
          text: ok === results.length
            ? `Both lights ${level === 0 ? 'off' : `at ${level}%`}`
            : `${ok} of ${results.length} lights set. ${failed.join('; ')}`,
        })
        setCameras((list) => list && list.map((cam) =>
          cam.info && results.some((r) => r.ok && r.cam === cam.id) ? { ...cam, info: { ...cam.info, light: level } } : cam))
      } catch (error) {
        setMessage('lights', { kind: 'error', text: (error as Error).message })
      }
    })

  const anyBusy = Object.values(busy).some(Boolean)
  const liveCamInfo = cameras?.find((c) => c.id === liveCam)
  const liveName = liveCamInfo ? (liveCamInfo.label ?? liveCamInfo.name) : `camera ${liveCam}`
  const noneOnline = cameras !== null && cameras.every((cam) => !cam.online)

  return (
    <section className="cameras">
      <div className="cameras__header">
        <h2>Cameras</h2>
        <button
          className="cameras__primary"
          onClick={snapBoth}
          disabled={anyBusy || !cameras?.length || liveCam !== null}
          title={liveCam !== null ? `Stop ${liveName}'s live preview first` : undefined}
        >
          {busy.all ? 'Snapping…' : 'Snap all cameras'}
        </button>
        {messages.all && <span className={`cameras__msg cameras__msg--${messages.all.kind}`}>{messages.all.text}</span>}
      </div>

      <div className="cameras__lights camera-card__light">
        <span>Both lights</span>
        <button className="cameras__primary" onClick={() => setBothLights(100)} disabled={busy.lights || !cameras?.length}>
          On
        </button>
        {[0, 25, 50].map((level) => (
          <button key={level} onClick={() => setBothLights(level)} disabled={busy.lights || !cameras?.length}>
            {level === 0 ? 'Off' : `${level}%`}
          </button>
        ))}
        {messages.lights && (
          <span className={`cameras__msg cameras__msg--${messages.lights.kind}`}>{messages.lights.text}</span>
        )}
      </div>

      {backendError && <p className="cameras__alert">{backendError}</p>}
      {!backendError && noneOnline && (
        <p className="cameras__alert">
          No camera found. Check that each camera's Serial Monitor says <code>Joined "…"</code> and that this
          computer is on the same Wi-Fi. If it does, but <code>cam1.local</code> still isn't found, set the IP it
          prints, e.g. <code>CAM1_HOST=192.168.137.23</code> in <code>printer_keys.env</code>, and restart the
          backend.
        </p>
      )}

      <div className="cameras__grid">
        {cameras?.map((cam) => {
          const latest = captures.find((c) => c.cam === cam.id)
          const message = messages[String(cam.id)]
          return (
            <article key={cam.id} className="camera-card">
              <header className="camera-card__top">
                <span className={`status-light status-light--${cam.online ? 'online' : 'offline'}`} />
                <h3>{cam.label ?? cam.name}</h3>
                {cam.label && <span className="camera-card__id">{cam.name}</span>}
                <span className="camera-card__where">
                  {cam.online && cam.info
                    ? `${cam.info.ip} · signal ${cam.info.rssi} dBm`
                    : `${cam.host}: ${cam.error ?? 'offline'}`}
                </span>
              </header>

              <div className="camera-card__view">
                {liveCam !== null && liveCam !== cam.id ? (
                  // Another camera is live: this one stays dark on purpose, so
                  // only one camera uses Cam A's Wi-Fi at a time.
                  <div className="camera-card__dark">
                    <strong>Showing {liveName} only</strong>
                    <span>{cam.label ?? cam.name} is paused while {liveName}'s live preview runs</span>
                  </div>
                ) : latest ? (
                  <a href={latest.url} target="_blank" rel="noreferrer">
                    <img src={latest.url} alt={`Latest photo from ${cam.name}`} />
                  </a>
                ) : (
                  <span className="camera-card__empty">No photo yet</span>
                )}
              </div>
              {liveCam === cam.id && (
                <p className="camera-card__caption camera-card__live">● Live in the Carriage panel preview</p>
              )}
              {latest && (liveCam === null || liveCam === cam.id) && (
                <p className="camera-card__caption">Last photo: {new Date(latest.takenAt).toLocaleString()}</p>
              )}

              <div className="camera-card__buttons">
                <button
                  className="cameras__primary"
                  onClick={() => snapOne(cam)}
                  disabled={anyBusy || !cam.online || (liveCam !== null && liveCam !== cam.id)}
                  title={liveCam !== null && liveCam !== cam.id ? `Stop ${liveName}'s live preview first` : undefined}
                >
                  {busy[String(cam.id)] ? 'Snapping…' : 'Snap'}
                </button>
                <button
                  onClick={() => rotate(cam)}
                  disabled={busy[`rotate${cam.id}`]}
                  title="Turn this camera's photos 90° clockwise (new photos)"
                >
                  Rotate ⟳{cam.rotation ? ` ${cam.rotation}°` : ''}
                </button>
                <button
                  onClick={() => mirror(cam)}
                  disabled={busy[`mirror${cam.id}`] || !cam.online}
                  className={cam.mirror ? 'camera-card__light--on' : undefined}
                  title="Mirror the picture left-right (new photos)"
                >
                  Mirror ⇆
                </button>
              </div>
              <div className="camera-card__light">
                <span>Light</span>
                {[0, 25, 50, 100].map((level) => (
                  <button
                    key={level}
                    onClick={() => setLight(cam, level)}
                    disabled={!cam.online || busy[`light${cam.id}`]}
                    className={cam.info?.light === level ? 'camera-card__light--on' : undefined}
                  >
                    {level === 0 ? 'Off' : `${level}%`}
                  </button>
                ))}
              </div>
              {message && <p className={`cameras__msg cameras__msg--${message.kind}`}>{message.text}</p>}
            </article>
          )
        })}
      </div>

      <h3 className="cameras__gallery-title">Saved photos</h3>
      {captures.length === 0 ? (
        <p className="camera-card__empty">No photos since this page was opened. Older ones are kept in the captures folder.</p>
      ) : (
        <div className="cameras__gallery">
          {captures.map((capture) => (
            <figure key={capture.file}>
              <a href={capture.url} target="_blank" rel="noreferrer">
                <img src={capture.url} alt={capture.file} loading="lazy" />
              </a>
              <figcaption>
                CAM-{capture.cam} · {new Date(capture.takenAt).toLocaleTimeString()}
              </figcaption>
            </figure>
          ))}
        </div>
      )}
    </section>
  )
}

export default CameraPanel
