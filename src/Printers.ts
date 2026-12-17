// The printer list lives in printers.json (repo root) so the backend can read
// it too. "shelf" and "marker" are for later: marker = the id of the alignment
// symbol stuck on that printer, which the camera will look for.
import printerList from '../printers.json'

export type Printer = {
  name: string
  model: string
  ip: string
  shelf: string | null
  marker: number | string | null
}

export const printers: Printer[] = printerList
