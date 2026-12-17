// Talks to the backend (Backend/server.js), which talks to the ESP32-CAMs.

export type CameraInfo = {
  cam: number
  role?: string
  name: string
  host: string
  ip: string
  rssi: number
  light: number
  lightSetBy: string
  hearingNano: boolean
  streamViewers: number
  captureFailures: number
  uptimeS: number
}

export type Camera = {
  id: number
  name: string
  label: string
  host: string
  ip: string | null
  online: boolean
  lastSeen: number | null
  info: CameraInfo | null
  error: string | null
  rotation: number // degrees clockwise that turn its picture upright (0, 90, 180, 270)
  mirror?: boolean // shown mirrored left-right
}

export type Capture = {
  file: string
  url: string
  cam: number | null
  printer: string | null
  bytes: number
  takenAt: number
}

export type SnapAllResult =
  | { cam: number; ok: true; capture: Capture }
  | { cam: number; ok: false; error: string }

export async function request<T>(url: string, method: 'GET' | 'POST' = 'GET', payload?: unknown): Promise<T> {
  let response: Response
  try {
    response = await fetch(url, {
      signal: AbortSignal.timeout(30_000), // never leave a button on "Working…" forever
      method,
      headers: payload === undefined ? undefined : { 'Content-Type': 'application/json' },
      body: payload === undefined ? undefined : JSON.stringify(payload),
    })
  } catch (error) {
    if ((error as Error).name === 'TimeoutError') throw new Error('The backend took more than 30 s to answer')
    throw new Error('Backend not running (start it with "npm run backend")')
  }
  const body = await response.json().catch(() => null)
  if (!response.ok) {
    if (response.status >= 500 && !body) throw new Error('Backend not running (start it with "npm run backend")')
    throw new Error(body?.error ?? `HTTP ${response.status}`)
  }
  return body as T
}

export const getCameras = () => request<Camera[]>('/api/cameras')
export const refreshCameras = () => request<Camera[]>('/api/cameras/refresh', 'POST')
export const getCaptures = (limit = 60) => request<Capture[]>(`/api/captures?limit=${limit}`)
export const snapCamera = (id: number) => request<Capture>(`/api/cameras/${id}/snap`, 'POST')
export const snapAll = () => request<SnapAllResult[]>('/api/snap-all', 'POST')
export const streamUrl = (id: number) => `/api/cameras/${id}/stream`
export const frameUrl = (id: number) => `/api/cameras/${id}/frame`
export type LightResult = { cam: number; ok: true; level: number } | { cam: number; ok: false; error: string }
export const setCameraRotation = (id: number, rotation: number) =>
  request<{ cam: number; rotation: number }>(`/api/cameras/${id}/rotation`, 'POST', { rotation })
export const setCameraMirror = (id: number, mirror: boolean) =>
  request<{ cam: number; mirror: boolean }>(`/api/cameras/${id}/mirror`, 'POST', { mirror })
export const setAllLights = (level: number) => request<LightResult[]>('/api/lights', 'POST', { level })
export const setCameraLight = (id: number, level: number) =>
  request<{ cam: number; level: number }>(`/api/cameras/${id}/light`, 'POST', { level })
