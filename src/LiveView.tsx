import { useEffect, useRef, useState } from 'react'
import { frameUrl } from './cameraApi'
import './LiveView.css'

// Live view, "newest frame" style (2026-12-17): the page asks the backend for
// the camera's newest picture, shows it, and asks again. A continuous stream
// fell behind and froze on the busy Wi-Fi; this way the picture can only be a
// little old, never stuck behind a queue. The backend keeps one stream per
// camera and shares it with every view.
// Saved photos carry an EXIF orientation tag and turn by themselves; these
// frames are turned here with CSS (rot-90 etc.).
export default function LiveView({ id, name, rotation, fps }: { id: number; name: string; rotation: number; fps: number }) {
  const ref = useRef<HTMLImageElement>(null)
  const [attempt, setAttempt] = useState(0)
  const [waiting, setWaiting] = useState(true)
  const [error, setError] = useState<string | null>(null)

  useEffect(() => {
    const img = ref.current
    if (!img) return
    let stopped = false
    let seq = 0
    let shown: string | null = null
    const controller = new AbortController()
    const minGapMs = 1000 / fps

    async function loop() {
      while (!stopped) {
        const t0 = performance.now()
        try {
          const res = await fetch(`${frameUrl(id)}?after=${seq}&fps=${fps}`, {
            cache: 'no-store',
            signal: controller.signal,
          })
          if (!res.ok) {
            const body = await res.json().catch(() => null)
            throw new Error(body?.error ?? `HTTP ${res.status}`)
          }
          seq = Number(res.headers.get('X-Frame-Seq')) || seq + 1
          const blob = await res.blob()
          if (stopped) return
          const url = URL.createObjectURL(blob)
          img!.src = url
          if (shown) URL.revokeObjectURL(shown)
          shown = url
          setWaiting(false)
          setError(null)
        } catch (e) {
          if (stopped) return
          setWaiting(true)
          setError((e as Error).message)
          await new Promise((r) => setTimeout(r, 1000))
          continue
        }
        const spent = performance.now() - t0
        if (spent < minGapMs) await new Promise((r) => setTimeout(r, minGapMs - spent))
      }
    }
    loop()
    return () => {
      stopped = true
      controller.abort()
      if (shown) URL.revokeObjectURL(shown)
    }
  }, [id, fps, attempt])

  return (
    <div className="live-view">
      <img ref={ref} className={rotation ? `rot-${rotation}` : undefined} alt={`Live view from ${name}`} />
      {waiting && <span className="live-view__reconnect">{error ? `Waiting for ${name}… (${error})` : 'Connecting…'}</span>}
      <button
        className="live-view__refresh"
        title="Reconnect the live view"
        onClick={() => setAttempt((a) => a + 1)}
      >
        ↻
      </button>
    </div>
  )
}
