// Printers (PrusaLink status) and the carriage position saved for each one.
import { type Capture, request } from './cameraApi'

export type PrinterPosition = {
  pos: number // carriage steps
  mm: number
  armDeg: number
  cam: number // which camera looks at it (1 = Cam A, 2 = Cam B)
  savedAt: string
}

export type PrinterInfo = {
  name: string
  model: string
  ip: string
  shelf: string | null
  marker: number | string | null // alignment symbol id, for later
  status: 'online' | 'offline' | 'not configured' | 'checking'
  error: string | null
  state: string | null // PrusaLink printer.state, e.g. PRINTING, IDLE, FINISHED
  isPrinting: boolean
  job: { progress: number | null; timeRemaining: number | null } | null
  temps: { nozzle: number | null; bed: number | null } | null
  position: PrinterPosition | null
  lastScan: Capture | null
}

const enc = encodeURIComponent

export const getPrinters = () => request<PrinterInfo[]>('/api/printers')
// at: the position read over Bluetooth (otherwise the backend asks Cam A).
export const savePosition = (name: string, cam: number, at?: { pos: number; armDeg: number }) =>
  request<PrinterInfo>(`/api/printers/${enc(name)}/position`, 'POST', { cam, ...at })
// Photo from the printer's saved camera without moving (Scan over Bluetooth).
export const photoPrinter = (name: string) =>
  request<{ capture: Capture; printer: PrinterInfo }>(`/api/printers/${enc(name)}/photo`, 'POST')
export const scanPrinter = (name: string) =>
  request<{ capture: Capture; printer: PrinterInfo }>(`/api/printers/${enc(name)}/scan`, 'POST')
