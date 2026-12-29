import { Terminal } from "./playground/xterm.mjs"
import { FitAddon } from "./playground/addon-fit.mjs"

const playground = document.querySelector(".playground")
const screen = playground.querySelector(".screen")
const status = playground.querySelector("output")
const previous = playground.querySelector(".previous")
const encoder = new TextEncoder()

// xterm.js measures the font once, so load the font first.
await document.fonts.load('13px "Geist Mono"')
const terminal = new Terminal({
  fontFamily: '"Geist Mono", monospace',
  fontSize: 13,
  cursorBlink: !matchMedia("(prefers-reduced-motion: reduce)").matches,
  minimumContrastRatio: 4.5,
  screenReaderMode: true,
  // Match the recordings from tools/demos/render.py.
  theme: {
    background: "#12162f", foreground: "#dfe3f5", cursor: "#ffd84d", cursorAccent: "#12162f",
    selectionBackground: "#3a4170",
    black: "#3a4170", red: "#ff6f7d", green: "#6fdc8c", yellow: "#ffd84d",
    blue: "#7d95ff", magenta: "#d58bff", cyan: "#6fdde3", white: "#dfe3f5",
    brightBlack: "#6d76a8", brightRed: "#ff8f9a", brightGreen: "#9af0ae", brightYellow: "#ffe88a",
    brightBlue: "#a3b4ff", brightMagenta: "#e3b0ff", brightCyan: "#9deef2", brightWhite: "#ffffff",
  },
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
  previous.disabled = true
  status.value = "Starting Linux and cjsh…"
  // The worker owns the shell, so a busy loop cannot freeze the page.
  const url = new URL("./playground/worker.js", import.meta.url)
  url.hash = terminal.cols + "x" + terminal.rows
  worker = new Worker(url, { type: "module" })
  worker.onmessage = ({ data }) => {
    if (!data) {
      previous.disabled = true
      status.value = "cjsh stopped. Select Restart to start a new session."
      return
    }
    if (previous.disabled) {
      previous.disabled = false
      status.value = "cjsh runs in this page."
    }
    terminal.write(data)
  }
  worker.onerror = event => {
    event.preventDefault()
    worker.terminate()
    previous.disabled = true
    status.value = "The playground stopped with an error. Check your connection and WebAssembly support. Select Restart to try again."
  }
}

terminal.onData(text => {
  if (!input) frame = requestAnimationFrame(sendInput)
  input += text
})
terminal.onResize(({ rows, cols }) => worker.postMessage({ size: [cols, rows] }))
new ResizeObserver(() => fit.fit()).observe(screen)
previous.addEventListener("click", () => {
  terminal.focus()
  terminal.input("\x1b[A")
})
playground.querySelector(".restart").addEventListener("click", () => {
  start()
  terminal.focus()
})
start()
