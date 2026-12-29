import { Terminal } from "./playground/xterm.mjs"
import { FitAddon } from "./playground/addon-fit.mjs"
import { SerializeAddon } from "./playground/addon-serialize.mjs"

const playground = document.querySelector(".playground")
const screen = playground.querySelector(".screen")
const status = playground.querySelector("output")
const previous = playground.querySelector(".previous")
const crt = document.querySelector(".crt")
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
    background: "#151821", foreground: "#d9dde8", cursor: "#ebc76a", cursorAccent: "#151821",
    selectionBackground: "#3a4052",
    black: "#3a4052", red: "#ec8088", green: "#8ccf9b", yellow: "#ebc76a",
    blue: "#8fa3ee", magenta: "#c79bea", cyan: "#82cbd2", white: "#d9dde8",
    brightBlack: "#7b839a", brightRed: "#f39ba1", brightGreen: "#a9dfb5", brightYellow: "#f2d891",
    brightBlue: "#abb9f5", brightMagenta: "#d8b6f2", brightCyan: "#a5dfe4", brightWhite: "#ffffff",
  },
})
const fit = new FitAddon()
terminal.loadAddon(fit)
const contents = new SerializeAddon()
terminal.loadAddon(contents)
terminal.open(screen)
fit.fit()

let worker
let input = ""
let frame
let stopped
// The 3D view, while it shows this session.
let view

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
  stopped = false
  previous.disabled = true
  status.value = "Starting Linux and cjsh…"
  // The worker owns the shell, so a busy loop cannot freeze the page.
  const url = new URL("../playground/3d/worker.js", import.meta.url)
  url.hash = terminal.cols + "x" + terminal.rows
  worker = new Worker(url, { type: "module" })
  worker.onmessage = ({ data }) => {
    if (!data) {
      stopped = true
      previous.disabled = true
      status.value = "cjsh stopped. Select Restart to start a new session."
      view?.onmessage({ data })
      return
    }
    if (previous.disabled) {
      previous.disabled = false
      status.value = "cjsh runs in this page."
    }
    // The 3D view starts with a copy of this terminal, so it gets only the output that follows the copy.
    terminal.write(data, () => view?.onmessage({ data }))
  }
  worker.onerror = event => {
    event.preventDefault()
    worker.terminate()
    stopped = true
    previous.disabled = true
    status.value = "The playground stopped with an error. Check your connection and WebAssembly support. Select Restart to try again."
    view?.onmessage({ data: null })
  }
}

terminal.onData(text => {
  // The 3D view answers the queries of the shell.
  if (view) return
  if (!input) frame = requestAnimationFrame(sendInput)
  input += text
})
terminal.onResize(({ rows, cols }) => worker.postMessage({ size: [cols, rows] }))
new ResizeObserver(() => crt.firstChild || fit.fit()).observe(screen)
previous.addEventListener("click", () => {
  terminal.focus()
  terminal.input("\x1b[A")
})
playground.querySelector(".restart").addEventListener("click", () => {
  start()
  terminal.focus()
})
start()

function showView() {
  const open = location.hash === "#3d" && innerWidth > 820
  document.documentElement.dataset.view = open ? "3d" : "flat"
  for (const part of document.body.children) part.inert = open && part !== crt
  if (open) {
    const page = document.createElement("iframe")
    page.title = "Playground on a 3D monitor"
    page.src = new URL("../playground/3d/index.html?3d=1", import.meta.url)
    crt.replaceChildren(page)
  } else if (crt.firstChild) {
    crt.replaceChildren()
    view = undefined
    fit.fit()
    terminal.focus()
  }
}

// playground-3d.js uses these functions.
window.playground = {
  // The result has the interface of the worker.
  connect(...size) {
    const port = {
      postMessage(data) {
        if (data.restart) {
          start()
          port.onmessage({ data: { restarted: true } })
        } else if (data.size) {
          terminal.resize(...data.size)
        } else {
          worker.postMessage(data)
        }
      },
      terminate() {},
    }
    terminal.resize(...size)
    terminal.write("", () => {
      view = port
      const data = contents.serialize()
      if (data) port.onmessage({ data })
      if (stopped) port.onmessage({ data: null })
    })
    return port
  },
  close() {
    history.pushState(null, "", location.pathname)
    showView()
  },
}
addEventListener("hashchange", showView)
showView()
