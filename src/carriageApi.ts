// Carriage (Nano) control. The backend passes these on to Cam A, which sends
// them to the Nano over the serial wires.
import { request } from './cameraApi'

// The Nano's STAT line, split into numbers by Cam A.
export type CarriageStat = {
  pos: number // steps; 80 steps = 1 mm, 0 = left switch after homing
  vmax: number // steps/s
  acc: number
  en: number
  sa: number // arm angle now, degrees
  st: number // arm target angle
  sv: number // arm speed, deg/s
  hold: number
  limL: number // 1 = left switch pressed
  limR: number
  mv: number // 1 = moving or homing
  homed: number // 1 = homed since power-up
  [key: string]: number
}

export type CarriageStatus = {
  online: boolean // Cam A answers
  error: string | null
  lastSeen: number | null
  job: string | null // e.g. "scanning Tigress"
  stepsPerMm: number
  link?: boolean // Cam A hears the Nano
  ageMs?: number | null
  lastLine?: string
  watchdogStops?: number
  stat: CarriageStat | null
}

export type LogLine = { n: number; t: number; text: string }

export const STEPS_PER_MM = 80

export const getCarriage = () => request<CarriageStatus>('/api/carriage')
export const sendCommand = (cmd: string) => request<unknown>('/api/carriage/command', 'POST', { cmd })
export const stopCarriage = () => request<unknown>('/api/carriage/stop', 'POST')
export const getCarriageLog = (since: number) =>
  request<{ next: number; lines: LogLine[] }>(`/api/carriage/log?since=${since}`)
