import { useState } from 'react'
import { refreshCameras } from './cameraApi'
import CameraPanel from './CameraPanel'
import CarriagePanel from './CarriagePanel'
import PrintersPanel from './PrintersPanel'
import './App.css'

// Live view frame-rate cap, shared by every preview on the page (the camera
// sends at most this many pictures a second; the Wi-Fi may give fewer).
const FPS_CHOICES = [5, 10, 15, 20]

function App() {
  // Which camera the Carriage panel's live preview is showing (null = none).
  // Only one camera is live at a time; the other camera's card goes dark.
  const [liveCam, setLiveCam] = useState<number | null>(null)
  const [fps, setFps] = useState(() => Number(localStorage.getItem('liveFps2')) || 5)
  // Refresh button: re-checks the cameras now and reloads every panel's data
  // without reloading the page (that would drop the Bluetooth connection).
  const [refreshKey, setRefreshKey] = useState(0)
  const [refreshing, setRefreshing] = useState(false)
  async function refreshAll() {
    setRefreshing(true)
    try {
      await refreshCameras()
    } catch {
      // backend down: the panels show their own error after reloading
    }
    setRefreshKey((k) => k + 1)
    setRefreshing(false)
  }
  const pickFps = (n: number) => {
    setFps(n)
    localStorage.setItem('liveFps2', String(n))
  }

  return (
    <main>
      <h1>My printers</h1>
      <div className="app__fps" title="Most pictures per second for every live preview (the Wi-Fi may give fewer)">
        <span>Live preview speed</span>
        {FPS_CHOICES.map((n) => (
          <button key={n} onClick={() => pickFps(n)} className={fps === n ? 'app__fps--on' : undefined}>
            {n} fps
          </button>
        ))}
        <button
          className="app__refresh"
          onClick={refreshAll}
          disabled={refreshing}
          title="Check the cameras again now and reload printers, photos and the live preview (keeps Bluetooth connected)"
        >
          {refreshing ? 'Refreshing…' : '⟳ Refresh'}
        </button>
      </div>
      <CarriagePanel fps={fps} onLiveCam={setLiveCam} refreshKey={refreshKey} />
      <PrintersPanel refreshKey={refreshKey} />
      <CameraPanel liveCam={liveCam} refreshKey={refreshKey} />
    </main>
  )
}

export default App
