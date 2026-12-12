import http from 'node:http'
import DigestClient from 'digest-fetch'

const username = process.env.MK4_USER
const password = process.env.TIGRESS

if (!username || !password) {
  throw new Error('Missing Tigress credentials')
}

const printer = new DigestClient(username, password)
let latest = { status: 'checking' }

async function pollPrinter() {
  try {
    const response = await printer.fetch(
      'http://192.168.11.1/api/v1/status',
      { signal: AbortSignal.timeout(10_000) },
    )

    if (!response.ok) {
      throw new Error(`Printer returned HTTP ${response.status}`)
    }

    const data = await response.json()
    latest = { status: 'online', data }
  } catch (error) {
    console.error('Could not read printer:', error)
    latest = { status: 'unavailable' }
  }

  setTimeout(pollPrinter, 30_000)
}

http.createServer((request, response) => {
  if (request.url !== '/api/printers') {
    response.writeHead(404)
    response.end()
    return
  }

  response.writeHead(200, { 'Content-Type': 'application/json' })
  response.end(JSON.stringify(latest))
}).listen(3001, '127.0.0.1')

pollPrinter()
console.log('Backend running at http://127.0.0.1:3001/api/printers')