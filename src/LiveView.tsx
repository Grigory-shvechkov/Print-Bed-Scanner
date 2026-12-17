import { useEffect, useRef, useState } from 'react'
import { streamUrl } from './cameraApi'
import './LiveView.css'

// MJPEG live stream (the camera sends 320x240 at up to 5 frames a second).
// Saved photos carry an EXIF orientation tag and turn by themselves; the
// stream has none, so it is turned here with CSS (rot-90 etc.).
// Auto-refresh: if the stream drops it retries every 3 s; ↻ reconnects by hand.
export default function LiveView({ id, name, rotation, fps }: { id: number; name: string; rotation: number; fps: number }) {
  const ref = useRef<HTMLImageElement>(null)
  const [attempt, setAttempt] = useState(0)
  const [reconnecting, setReconnecting] = useState(false)

  useEffect(() => {
    const img = ref.current
    if (!img) return
    img.src = `${streamUrl(id)}?fps=${fps}&t=${Date.now()}` // new query string = new connection
    return () => {
      img.removeAttribute('src') // stops the download without firing onError
    }
  }, [id, attempt, fps])

  useEffect(() => {
    if (!reconnecting) return
    const t = setTimeout(() => setAttempt((a) => a + 1), 3000)
    return () => clearTimeout(t)
  }, [reconnecting, attempt])

  return (
    <div className="live-view">
      <img
        ref={ref}
        className={rotation ? `rot-${rotation}` : undefined}
        alt={`Live view from ${name}`}
        onLoad={() => setReconnecting(false)}
        onError={(e) => {
          if (e.currentTarget.getAttribute('src')) setReconnecting(true)
        }}
      />
      {reconnecting && <span className="live-view__reconnect">Reconnecting…</span>}
      <button
        className="live-view__refresh"
        title="Reconnect the live view"
        onClick={() => {
          setReconnecting(false)
          setAttempt((a) => a + 1)
        }}
      >
        ↻
      </button>
    </div>
  )
}
