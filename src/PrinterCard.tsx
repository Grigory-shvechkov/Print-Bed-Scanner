import './printerCard.css'

type printerStatus = 'online' | 'ofline' | 'error'

type printerCardProps = {
    name: string
    status: printerStatus
    isPrinting: boolean
    imageUrl?: string
}

function PrinterCard({ name, status, isPrinting, imageUrl }: printerCardProps) {
   return (
    <article className="printer-card">
      <div className="printer-card__image">
        {imageUrl ? (
          <img src={imageUrl} alt={`Snapshot of ${name}`} />
        ) : (
          <span role="img" aria-label="Printer">🖨️</span>
        )}
      </div>

      <h2>{name}</h2>

      <p className="printer-card__status">
        <span className={`status-light status-light--${status}`} />
        <span>Status: {status}</span>
      </p>

      <p>Printing: {isPrinting ? 'Yes' : 'No'}</p>
    </article>
  )
}

export default PrinterCard
