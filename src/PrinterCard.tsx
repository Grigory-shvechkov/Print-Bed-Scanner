import type { ReactNode } from 'react'
import './PrinterCard.css'

type printerStatus = 'online' | 'offline' | 'error'

type printerCardProps = {
    name: string
    status: printerStatus
    isPrinting: boolean
    imageUrl?: string
    statusText?: string // shown instead of the status word, e.g. "not configured"
    details?: ReactNode // extra lines: model, state, progress, saved position
    children?: ReactNode // buttons at the bottom
}

function PrinterCard({ name, status, isPrinting, imageUrl, statusText, details, children }: printerCardProps) {
   return (
    <article className="printer-card">
      <div className="printer-card__image">
        {imageUrl ? (
          <a href={imageUrl} target="_blank" rel="noreferrer">
            <img src={imageUrl} alt={`Snapshot of ${name}`} />
          </a>
        ) : (
          <span role="img" aria-label="Printer">🖨️</span>
        )}
      </div>

      <h2>{name}</h2>

      <p className="printer-card__status">
        <span className={`status-light status-light--${status}`} />
        <span>Status: {statusText ?? status}</span>
      </p>

      <p>Printing: {isPrinting ? 'Yes' : 'No'}</p>

      {details && <div className="printer-card__details">{details}</div>}
      {children && <div className="printer-card__actions">{children}</div>}
    </article>
  )
}

export default PrinterCard
