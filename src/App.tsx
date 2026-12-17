import { useState } from 'react'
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
      </div>
      <CarriagePanel fps={fps} onLiveCam={setLiveCam} />
      <PrintersPanel />
      <CameraPanel liveCam={liveCam} />
    </main>
  )
}

export default App
