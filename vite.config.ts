import react from '@vitejs/plugin-react'
import { defineConfig } from 'vite'

// https://vite.dev/config/
export default defineConfig({
  plugins: [react()],
  server: {
    // The backend (npm run backend) talks to the cameras and saves the photos.
    proxy: {
      '/api': 'http://127.0.0.1:3001',
      '/captures': 'http://127.0.0.1:3001',
    },
  },
})
