import { Terminal } from "./playground/xterm.mjs"
import { FitAddon } from "./playground/addon-fit.mjs"

const playground = document.querySelector(".playground")
const screen = playground.querySelector(".screen")
const status = playground.querySelector("output")
const encoder = new TextEncoder()

// xterm.js measures the font once, so load the font first.
await document.fonts.load('13px "Geist Mono"')
const terminal = new Terminal({
  fontFamily: '"Geist Mono", monospace',
  fontSize: 13,
  cursorBlink: !matchMedia("(prefers-reduced-motion: reduce)").matches,
  minimumContrastRatio: 4.5,
  screenReaderMode: true,
  theme: { background: "#151517", foreground: "#fafafa", cursor: "#90a5ff" },
})
const fit = new FitAddon()
terminal.loadAddon(fit)
terminal.open(screen)
fit.fit()

let worker
let input = ""
let frame

// The guest offers 16 input buffers of one page each. Batch fast typing and split long pastes.
function sendInput() {
  const bytes = new Uint8Array(4096)
  const { read, written } = encoder.encodeInto(input, bytes)
  worker.postMessage(bytes.subarray(0, written), [bytes.buffer])
  input = input.slice(read)
  if (input) frame = requestAnimationFrame(sendInput)
}

function start() {
  cancelAnimationFrame(frame)
  input = ""
  worker?.terminate()
  terminal.reset()
  status.value = "Starting Linux and cjsh…"
  // The worker owns the shell, so a busy loop cannot freeze the page.
  const url = new URL("./playground/worker.js", import.meta.url)
  url.hash = terminal.cols + "x" + terminal.rows
  worker = new Worker(url, { type: "module" })
  let ready = false
  worker.onmessage = ({ data }) => {
    if (!data) {
      status.value = "cjsh stopped. Select Restart to start a new session."
      return
    }
    if (!ready) {
      ready = true
      status.value = "cjsh runs in this page. Press ↑ for examples or Ctrl+R to search history."
    }
    terminal.write(data)
  }
  worker.onerror = event => {
    event.preventDefault()
    worker.terminate()
    status.value = "The playground stopped with an error. Check your connection and WebAssembly support. Select Restart to try again."
  }
}

terminal.onData(text => {
  if (!input) frame = requestAnimationFrame(sendInput)
  input += text
})
terminal.onResize(({ rows, cols }) => worker.postMessage({ size: [cols, rows] }))
new ResizeObserver(() => fit.fit()).observe(screen)
playground.querySelector("button").addEventListener("click", () => {
  start()
  terminal.focus()
})
start()
