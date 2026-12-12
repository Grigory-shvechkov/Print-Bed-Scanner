import PrinterCard from './PrinterCard'

function App() {
  return (
    <main>
      <h1>My printers</h1>
      <PrinterCard name="Prusa MK4" status="online" isPrinting={false} />
    </main>
  )
}

export default App