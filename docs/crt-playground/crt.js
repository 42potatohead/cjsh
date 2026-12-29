import * as THREE from "three"
import { OrbitControls } from "three/addons/controls/OrbitControls.js"
import { CSS3DRenderer, CSS3DObject } from "three/addons/renderers/CSS3DRenderer.js"
import { RoundedBoxGeometry } from "three/addons/geometries/RoundedBoxGeometry.js"
import { Terminal } from "./assets/playground/xterm.mjs"
import { FitAddon } from "./assets/playground/addon-fit.mjs"

const U = 200 // 1 design unit = 200 CSS pixels so WebGL and CSS3DRenderer align 1:1.
const SCREEN_PX_W = 860
const SCREEN_PX_H = 560
const SCREEN_W = SCREEN_PX_W / U // 4.30 design units
const SCREEN_H = SCREEN_PX_H / U // 2.80 design units
const SCREEN_Y = 0.18
const SCREEN_Z = 1.18

const v3 = (x, y, z) => new THREE.Vector3(x * U, y * U, z * U)

const MONITOR_CENTER = v3(0, -0.12, -0.2)
const IDLE_MS = (() => {
  const sec = Number(new URLSearchParams(location.search).get("idle"))
  return Number.isFinite(sec) && sec > 0 ? sec * 1000 : 25_000
})()

const INTRO_START = {
  pos: v3(-6.4, 2.25, 11.4),
  target: v3(0.15, -0.25, -0.1),
}

const CAMERA_PRESETS = {
  screen: {
    pos: v3(0, 0.02, 8.65),
    target: v3(0, -0.02, 1.18),
    orbitOnly: false,
    autoRotate: false,
    hint: "Select screen to type · Drag outside bezel or pick a view to inspect labels",
  },
  left: {
    pos: v3(-6.6, 0.16, 0.05),
    target: v3(-2.4, 0.12, 0.05),
    orbitOnly: true,
    autoRotate: false,
    hint: "Left caution label: sandboxed Web Worker VM architecture",
  },
  rear: {
    pos: v3(0, 0.22, -7.55),
    target: v3(0, 0.05, -2.25),
    orbitOnly: true,
    autoRotate: false,
    hint: "Rear spec plate: guest Linux, v86, and frontend build stack",
  },
  right: {
    pos: v3(6.6, 0.16, 0.05),
    target: v3(2.4, 0.12, 0.05),
    orbitOnly: true,
    autoRotate: false,
    hint: "Right operator card: shortcuts, bezel keys, and camera controls",
  },
  orbit: {
    pos: v3(6.4, 2.35, 8.2),
    target: MONITOR_CENTER.clone(),
    orbitOnly: true,
    autoRotate: true,
    hint: "Orbiting monitor · Drag to inspect manually or select Refocus terminal",
  },
}

const hudTopEl = document.querySelector(".hud-top")
const hudBottomEl = document.querySelector(".hud-bottom")
const edgeTopBtn = document.querySelector(".edge-top")
const edgeBottomBtn = document.querySelector(".edge-bottom")
const stageEl = document.querySelector(".stage")
const cssLayerEl = document.querySelector(".css3d-layer")
const webglLayerEl = document.querySelector(".webgl-layer")
const hintEl = document.querySelector(".hud-hint")
const flatStageEl = document.querySelector(".flat-stage")
const flatHostEl = document.querySelector(".flat-host")
const screenShellEl = document.querySelector(".crt-screen-shell")
const screenEl = screenShellEl.querySelector(".screen")
const statusGroupEl = document.querySelector(".status-group")
const flatStatusSlotEl = document.querySelector(".flat-status-slot")
const statusEl = document.querySelector(".status")
const ledEls = [...document.querySelectorAll(".led")]
const refocusBtn = document.querySelector(".refocus")
const flatPreviousBtn = document.querySelector(".flat-previous")
const flatRestartBtn = document.querySelector(".flat-restart")
const flatBtn = document.querySelector(".toggle-flat")
const guideLinkEl = document.querySelector(".guide-link")
const formalDocsLinkEl = document.querySelector(".formal-docs")
const viewButtons = [...document.querySelectorAll(".camera-bar button")]

// Point the Playground guide link at how-to/playground/ relative to whichever docs base is active.
if (guideLinkEl && formalDocsLinkEl) {
  const base = formalDocsLinkEl.getAttribute("href") || "./docs/"
  guideLinkEl.setAttribute("href", base + "how-to/playground/")
}

const reducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)")
const narrowViewport = window.matchMedia("(max-width: 820px)")

let vmState = "booting"
let powerOn = true
let flatMode = false
let activeView = "screen"
let orbitOnlyMode = false
let introActive = false
let idleActive = false
let idleReturn = null
let idlePointerOrigin = null
let lastActivityAt = performance.now()
let barsIntroDone = false
let topBarOpen = true
let bottomBarOpen = true
let pointerY = -1
let sceneReady = false

// ---------------------------------------------------------------------------
// 1. Live cjsh + Linux v86 terminal (reuses existing playground worker/assets)
// ---------------------------------------------------------------------------

const encoder = new TextEncoder()
await document.fonts.load('500 17px "Geist Mono"')

const terminal = new Terminal({
  fontFamily: '"Geist Mono", monospace',
  fontSize: 17,
  fontWeight: "500",
  fontWeightBold: "700",
  lineHeight: 1.24,
  cursorBlink: !reducedMotion.matches,
  minimumContrastRatio: 7,
  screenReaderMode: true,
  theme: {
    background: "#0a0e20",
    foreground: "#f5f7ff",
    cursor: "#ffe05c",
    cursorAccent: "#0a0e20",
    selectionBackground: "#445194",
    black: "#444d82",
    red: "#ff7c89",
    green: "#7ee89c",
    yellow: "#ffe05c",
    blue: "#94abff",
    magenta: "#e0a3ff",
    cyan: "#82edf2",
    white: "#f5f7ff",
    brightBlack: "#8590c4",
    brightRed: "#ffa1ab",
    brightGreen: "#a8f7bc",
    brightYellow: "#ffef9e",
    brightBlue: "#b8c7ff",
    brightMagenta: "#ecc2ff",
    brightCyan: "#b0f5f9",
    brightWhite: "#ffffff",
  },
})

const fit = new FitAddon()
terminal.loadAddon(fit)
terminal.open(screenEl)

let worker = null
let pendingInput = ""
let inputFrame = 0
let restartFallbackTimer = 0
let outputReady = false

function setBarState(topOpen, bottomOpen) {
  topBarOpen = topOpen
  bottomBarOpen = bottomOpen
  hudTopEl.dataset.open = String(topOpen)
  hudBottomEl.dataset.open = String(bottomOpen)
  document.body.classList.toggle("bottom-bar-open", bottomOpen)
}

function updateBarsFromPointer(y = pointerY) {
  if (flatMode || !barsIntroDone) {
    setBarState(true, true)
    return
  }
  const topFocus = Boolean(hudTopEl.querySelector(":focus-visible"))
  const bottomFocus = Boolean(hudBottomEl.querySelector(":focus-visible"))
  const topHover = hudTopEl.matches(":hover") || edgeTopBtn.matches(":hover")
  const bottomHover = hudBottomEl.matches(":hover") || edgeBottomBtn.matches(":hover")

  const nextTop =
    topFocus || topHover || (y >= 0 && (topBarOpen ? y <= 112 : y <= 54))
  const nextBottom =
    bottomFocus ||
    bottomHover ||
    (y >= 0 && (bottomBarOpen ? y >= window.innerHeight - 112 : y >= window.innerHeight - 54))
  setBarState(nextTop, nextBottom)
}

function startIntroBarFlyAway() {
  if (barsIntroDone) return
  barsIntroDone = true
  hudTopEl.classList.add("intro-exit")
  hudBottomEl.classList.add("intro-exit")
  updateBarsFromPointer()
  setTimeout(() => {
    hudTopEl.classList.remove("intro-exit")
    hudBottomEl.classList.remove("intro-exit")
  }, 1150)
}

edgeTopBtn.addEventListener("click", () => setBarState(true, bottomBarOpen))
edgeBottomBtn.addEventListener("click", () => setBarState(topBarOpen, true))
edgeTopBtn.addEventListener("pointerenter", () => setBarState(true, bottomBarOpen))
edgeBottomBtn.addEventListener("pointerenter", () => setBarState(topBarOpen, true))
hudTopEl.addEventListener("focusin", () => updateBarsFromPointer())
hudTopEl.addEventListener("focusout", () => requestAnimationFrame(() => updateBarsFromPointer()))
hudBottomEl.addEventListener("focusin", () => updateBarsFromPointer())
hudBottomEl.addEventListener("focusout", () => requestAnimationFrame(() => updateBarsFromPointer()))

function syncIndicators() {
  const effective = powerOn ? vmState : "off"
  for (const el of ledEls) el.dataset.state = effective
  screenShellEl.dataset.power = powerOn ? "on" : "off"
  updateHardwareVisuals?.()
}

function triggerCrtFlash() {
  if (reducedMotion.matches || flatMode) return
  screenShellEl.classList.remove("flashing")
  void screenShellEl.offsetWidth
  screenShellEl.classList.add("flashing")
}

screenShellEl.addEventListener("animationend", () => {
  screenShellEl.classList.remove("flashing")
})

function sendInput() {
  if (!worker) return
  const bytes = new Uint8Array(4096)
  const { read, written } = encoder.encodeInto(pendingInput, bytes)
  worker.postMessage(bytes.subarray(0, written), [bytes.buffer])
  pendingInput = pendingInput.slice(read)
  if (pendingInput) inputFrame = requestAnimationFrame(sendInput)
}

function spawnWorker() {
  worker?.terminate()
  const url = new URL("./worker.js", import.meta.url)
  url.hash = `${terminal.cols}x${terminal.rows}`
  worker = new Worker(url, { type: "module" })

  worker.onmessage = ({ data }) => {
    if (data && typeof data === "object" && data.restarted) {
      clearTimeout(restartFallbackTimer)
      return
    }
    if (data && typeof data === "object" && data.respawn) {
      clearTimeout(restartFallbackTimer)
      spawnWorker()
      return
    }
    if (!data) {
      vmState = "stopped"
      flatPreviousBtn.disabled = true
      statusEl.value = flatMode
        ? "cjsh stopped. Select Restart to start a new session."
        : "cjsh stopped. Select RST on the monitor to start a new session."
      syncIndicators()
      return
    }
    if (!outputReady) {
      outputReady = true
      vmState = "ready"
      flatPreviousBtn.disabled = false
      lastActivityAt = performance.now()
      statusEl.value = "cjsh runs in this page."
      syncIndicators()
    }
    terminal.write(data)
  }

  worker.onerror = event => {
    event.preventDefault()
    clearTimeout(restartFallbackTimer)
    worker.terminate()
    worker = null
    vmState = "error"
    flatPreviousBtn.disabled = true
    statusEl.value = "The playground stopped with an error. Check WebAssembly support and select Restart."
    syncIndicators()
  }
}

function startSession() {
  cancelAnimationFrame(inputFrame)
  clearTimeout(restartFallbackTimer)
  pendingInput = ""
  outputReady = false
  flatPreviousBtn.disabled = true
  terminal.reset()
  vmState = "booting"
  statusEl.value = "Starting Linux and cjsh…"
  if (!powerOn) powerOn = true
  syncIndicators()
  triggerCrtFlash()

  // Reuse the running worker for instant (~140ms) snapshot restore; respawn if a shell loop blocks it.
  if (worker) {
    worker.postMessage({ restart: true, size: [terminal.cols, terminal.rows] })
    restartFallbackTimer = setTimeout(() => {
      spawnWorker()
    }, 650)
  } else {
    spawnWorker()
  }
}

terminal.onData(text => {
  markUserActive(true)
  if (!worker || !powerOn) return
  if (!pendingInput) inputFrame = requestAnimationFrame(sendInput)
  pendingInput += text
})

terminal.onResize(({ rows, cols }) => {
  worker?.postMessage({ size: [cols, rows] })
})

let lastScreenW = 0
let lastScreenH = 0
new ResizeObserver(() => {
  const w = Math.round(screenEl.clientWidth)
  const h = Math.round(screenEl.clientHeight)
  if (w > 0 && h > 0 && (w !== lastScreenW || h !== lastScreenH)) {
    lastScreenW = w
    lastScreenH = h
    fit.fit()
  }
}).observe(screenEl)

function togglePower() {
  powerOn = !powerOn
  syncIndicators()
  if (powerOn) {
    triggerCrtFlash()
    if (!flatMode && activeView === "screen") terminal.focus()
  }
}

refocusBtn.addEventListener("click", () => {
  selectView("screen")
  terminal.focus()
})

flatPreviousBtn.addEventListener("click", () => {
  if (flatPreviousBtn.disabled) return
  terminal.focus()
  terminal.input("\x1b[A")
})

flatRestartBtn.addEventListener("click", () => {
  startSession()
  terminal.focus()
})

const FLY_KEYS = new Set([
  "KeyW",
  "KeyA",
  "KeyS",
  "KeyD",
  "KeyQ",
  "KeyE",
  "ArrowUp",
  "ArrowDown",
  "ArrowLeft",
  "ArrowRight",
  "Space",
  "ShiftLeft",
  "ShiftRight",
])
const heldFlyKeys = new Set()

function isTerminalFocused() {
  return Boolean(screenEl.contains(document.activeElement))
}

function blurTerminal() {
  if (isTerminalFocused() && document.activeElement instanceof HTMLElement) {
    document.activeElement.blur()
  }
}

// Prevent text selection or terminal clicks from rotating the 3D camera.
screenShellEl.addEventListener("pointerdown", event => {
  if (!flatMode && !orbitOnlyMode) {
    event.stopPropagation()
    heldFlyKeys.clear()
    if (activeView !== "screen") selectView("screen")
    terminal.focus()
  }
})

// ---------------------------------------------------------------------------
// 2. High-resolution CanvasTexture generators for monitor hardware spec labels
// ---------------------------------------------------------------------------

function makeCanvasTexture(width, height, draw) {
  const canvas = document.createElement("canvas")
  canvas.width = width
  canvas.height = height
  const ctx = canvas.getContext("2d")
  draw(ctx, width, height)
  const texture = new THREE.CanvasTexture(canvas)
  texture.colorSpace = THREE.SRGBColorSpace
  texture.anisotropy = 8
  texture.needsUpdate = true
  return texture
}

function drawScrews(ctx, w, h, inset = 22) {
  for (const [x, y] of [
    [inset, inset],
    [w - inset, inset],
    [inset, h - inset],
    [w - inset, h - inset],
  ]) {
    ctx.fillStyle = "#5c6068"
    ctx.beginPath()
    ctx.arc(x, y, 8, 0, Math.PI * 2)
    ctx.fill()
    ctx.strokeStyle = "#26282e"
    ctx.lineWidth = 2.5
    ctx.beginPath()
    ctx.moveTo(x - 5, y - 3)
    ctx.lineTo(x + 5, y + 3)
    ctx.stroke()
  }
}

function createRearSpecTexture() {
  return makeCanvasTexture(1280, 840, (ctx, w, h) => {
    // Brushed metallic aluminum spec plate
    const grad = ctx.createLinearGradient(0, 0, w, h)
    grad.addColorStop(0, "#d8d5c9")
    grad.addColorStop(0.5, "#e5e2d8")
    grad.addColorStop(1, "#c7c3b7")
    ctx.fillStyle = grad
    ctx.fillRect(0, 0, w, h)

    ctx.strokeStyle = "#1d202b"
    ctx.lineWidth = 6
    ctx.strokeRect(14, 14, w - 28, h - 28)
    drawScrews(ctx, w, h, 34)

    // Header band
    ctx.fillStyle = "#15192d"
    ctx.fillRect(58, 36, w - 116, 108)
    ctx.fillStyle = "#ffd84d"
    ctx.fillRect(58, 138, w - 116, 6)

    ctx.fillStyle = "#f2f4ff"
    ctx.font = '700 36px "Geist Mono", monospace'
    ctx.fillText("CJ'S SHELL COMPUTING SYSTEMS", 84, 86)
    ctx.fillStyle = "#8ce8ea"
    ctx.font = '500 22px "Geist Mono", monospace'
    ctx.fillText("MODEL CJSH-CRT-96  //  CLIENT-SIDE WEBASSEMBLY TERMINAL", 84, 122)

    // Spec table
    const rows = [
      ["GUEST KERNEL", "Linux 6.18.71 (x86 · pre-booted snapshot)"],
      ["SHELL + UTILS", "cjsh Release (-O3) + BusyBox 1.38.0"],
      ["FIRMWARE", "SeaBIOS 1.16.2 · zstd VM state snapshot"],
      ["VM RUNTIME", "v86 WebAssembly · 80 MB RAM · virtio-console0"],
      ["TERMINAL UI", "xterm.js + FitAddon · Geist Mono · WCAG >= 7"],
      ["3D RENDERER", "Three.js WebGLRenderer + CSS3DRenderer (procedural)"],
      ["PAGE STACK", "Static HTML + ES modules · zero server backend"],
      ["SOURCE + DOCS", "github.com/cjshell/cjsh · cjshell.github.io/cjsh"],
    ]

    let y = 188
    rows.forEach(([label, value], index) => {
      if (index % 2 === 0) {
        ctx.fillStyle = "#0000000e"
        ctx.fillRect(58, y - 34, w - 116, 54)
      }
      ctx.fillStyle = "#2436d9"
      ctx.font = '700 22px "Geist Mono", monospace'
      ctx.fillText(label, 78, y)

      ctx.fillStyle = "#161926"
      ctx.font = '500 23px "Geist Mono", monospace'
      ctx.fillText(value, 310, y)
      y += 56
    })

    // Bottom compliance & barcode strip
    ctx.strokeStyle = "#1d202b"
    ctx.lineWidth = 3
    ctx.beginPath()
    ctx.moveTo(58, 666)
    ctx.lineTo(w - 58, 666)
    ctx.stroke()

    ctx.fillStyle = "#161926"
    ctx.font = '700 21px "Geist Mono", monospace'
    ctx.fillText("SERIAL NO: CJSH-2026-WASM-0096", 74, 706)
    ctx.font = '500 18px "Geist Mono", monospace'
    ctx.fillStyle = "#32374a"
    ctx.fillText("LICENSES: MIT (cjsh) · GPLv2 (Linux, BusyBox) · BSD (v86)", 74, 740)
    ctx.fillText("ALL SOURCE ARCHIVES SHIP UNDER /playground/#source-and-licenses", 74, 770)

    // Barcode graphic on bottom right
    let bx = 918
    const pattern = [4, 2, 6, 2, 2, 4, 2, 6, 4, 2, 2, 2, 6, 4, 2, 4, 2, 2, 6, 2, 4, 2, 4, 6, 2, 2, 4, 4, 2, 6]
    ctx.fillStyle = "#141620"
    pattern.forEach((width, i) => {
      if (i % 2 === 0) ctx.fillRect(bx, 684, width * 2.2, 74)
      bx += width * 2.2 + 3
    })
    ctx.font = '600 16px "Geist Mono", monospace'
    ctx.fillText("*CJSH-CRT-96*", 966, 782)
  })
}

function createLeftCautionTexture() {
  return makeCanvasTexture(840, 600, (ctx, w, h) => {
    ctx.fillStyle = "#f2eee2"
    ctx.fillRect(0, 0, w, h)
    ctx.strokeStyle = "#181a24"
    ctx.lineWidth = 8
    ctx.strokeRect(14, 14, w - 28, h - 28)

    // Yellow and black hazard header clipped cleanly inside the border
    ctx.save()
    ctx.beginPath()
    ctx.rect(26, 26, w - 52, 112)
    ctx.clip()
    ctx.fillStyle = "#ffd84d"
    ctx.fillRect(26, 26, w - 52, 112)
    ctx.fillStyle = "#141620"
    for (let x = -40; x < w; x += 48) {
      ctx.beginPath()
      ctx.moveTo(x, 26)
      ctx.lineTo(x + 22, 26)
      ctx.lineTo(x + 4, 54)
      ctx.lineTo(x - 18, 54)
      ctx.closePath()
      ctx.fill()
    }
    ctx.restore()
    ctx.fillStyle = "#141620"
    ctx.font = '700 36px "Geist Mono", monospace'
    ctx.fillText("CAUTION · SANDBOXED VM", 48, 108)

    const items = [
      ["WEB WORKER ISOLATION", "v86 runs off the main thread so shell loops", "never freeze the page or controls."],
      ["ZERO NETWORK ACCESS", "The Linux guest runs completely offline", "inside browser memory."],
      ["ZERO HOST FILE ACCESS", "Commands cannot read or modify files", "on your computer."],
      ["EPHEMERAL SESSION", "Select Restart or reload the page to", "discard changes and restore examples."],
    ]

    let y = 186
    for (const [title, line1, line2] of items) {
      ctx.fillStyle = "#2436d9"
      ctx.fillRect(46, y - 22, 12, 24)
      ctx.fillStyle = "#141620"
      ctx.font = '700 22px "Geist Mono", monospace'
      ctx.fillText(title, 72, y)
      ctx.fillStyle = "#31364a"
      ctx.font = '500 20px "Geist Mono", monospace'
      ctx.fillText(line1, 72, y + 30)
      ctx.fillText(line2, 72, y + 56)
      y += 96
    }

    ctx.fillStyle = "#141620"
    ctx.font = '600 17px "Geist Mono", monospace'
    ctx.fillText("BUILD RECIPE: .github/scripts/playground/build.sh", 48, h - 38)
  })
}

function createRightGuideTexture() {
  return makeCanvasTexture(840, 600, (ctx, w, h) => {
    ctx.fillStyle = "#161b34"
    ctx.fillRect(0, 0, w, h)
    ctx.strokeStyle = "#8ce8ea"
    ctx.lineWidth = 6
    ctx.strokeRect(16, 16, w - 32, h - 32)

    ctx.fillStyle = "#2436d9"
    ctx.fillRect(28, 28, w - 56, 86)
    ctx.fillStyle = "#ffffff"
    ctx.font = '700 32px "Geist Mono", monospace'
    ctx.fillText("OPERATOR CARD · CRT-96", 52, 82)

    const entries = [
      ["TYPE IN CJSH", "Select the glass screen to focus TTY0"],
      ["FLY CAMERA", "Unfocus screen, then use WASD or Arrows"],
      ["ELEVATION", "Hold E / Q or Space / Shift for up/down"],
      ["ORBIT MONITOR", "Drag outside bezel or select Orbit"],
      ["HISTORY SEARCH", "Press Arrow Up or Ctrl+R in cjsh"],
      ["BEZEL KEYS", "Click RST or PWR on the front chin"],
      ["FLAT / DOCS", "Hover top edge for Flat view & Formal docs"],
    ]

    let y = 166
    for (const [key, desc] of entries) {
      ctx.fillStyle = "#ffd84d"
      ctx.font = '700 21px "Geist Mono", monospace'
      ctx.fillText(key, 52, y)
      ctx.fillStyle = "#dfe3f5"
      ctx.font = '500 21px "Geist Mono", monospace'
      ctx.fillText(desc, 278, y)
      ctx.fillStyle = "#2f396b"
      ctx.fillRect(52, y + 16, w - 104, 2)
      y += 58
    }

    ctx.fillStyle = "#8ce8ea"
    ctx.font = '500 18px "Geist Mono", monospace'
    ctx.fillText("TRY: help  |  busybox --list  |  cat hello.sh", 52, h - 38)
  })
}

function createFrontBadgeTexture() {
  return makeCanvasTexture(380, 96, (ctx, w, h) => {
    ctx.fillStyle = "#171c34"
    ctx.fillRect(0, 0, w, h)
    ctx.strokeStyle = "#48527d"
    ctx.lineWidth = 4
    ctx.strokeRect(4, 4, w - 8, h - 8)
    ctx.fillStyle = "#f2f4ff"
    ctx.font = '700 42px "Geist Mono", monospace'
    ctx.fillText("CJSH", 24, 62)
    ctx.fillStyle = "#ffd84d"
    ctx.fillRect(142, 26, 16, 40)
    ctx.fillStyle = "#8ce8ea"
    ctx.font = '600 22px "Geist Mono", monospace'
    ctx.fillText("CRT-96", 178, 57)
  })
}

function createButtonLegendTexture() {
  return makeCanvasTexture(512, 80, (ctx, w, h) => {
    ctx.clearRect(0, 0, w, h)
    ctx.fillStyle = "#cfd6f5"
    ctx.font = '700 30px "Geist Mono", monospace'
    ctx.textAlign = "center"
    ctx.fillText("RST", 144, 52)
    ctx.fillText("PWR", 368, 52)
  })
}

function createPlasticGrainTexture(baseHex) {
  const base = new THREE.Color(baseHex)
  const br = Math.round(base.r * 255)
  const bg = Math.round(base.g * 255)
  const bb = Math.round(base.b * 255)
  const texture = makeCanvasTexture(256, 256, (ctx, w, h) => {
    const img = ctx.createImageData(w, h)
    const data = img.data
    let seed = (br << 16) ^ (bg << 8) ^ bb ^ 961996
    for (let i = 0; i < data.length; i += 4) {
      seed = (seed * 1664525 + 1013904223) >>> 0
      const delta = ((seed >>> 24) % 11) - 5
      data[i] = Math.max(0, Math.min(255, br + delta))
      data[i + 1] = Math.max(0, Math.min(255, bg + delta))
      data[i + 2] = Math.max(0, Math.min(255, bb + delta))
      data[i + 3] = 255
    }
    ctx.putImageData(img, 0, 0)
  })
  texture.wrapS = THREE.RepeatWrapping
  texture.wrapT = THREE.RepeatWrapping
  texture.repeat.set(5, 5)
  return texture
}

function createGlowHaloTexture() {
  return makeCanvasTexture(512, 512, (ctx, w, h) => {
    const grad = ctx.createRadialGradient(w / 2, h / 2, 24, w / 2, h / 2, w / 2)
    grad.addColorStop(0, "rgba(104, 134, 255, 0.72)")
    grad.addColorStop(0.45, "rgba(48, 72, 214, 0.28)")
    grad.addColorStop(1, "rgba(8, 12, 32, 0)")
    ctx.fillStyle = grad
    ctx.fillRect(0, 0, w, h)
  })
}

function createIoLegendTexture() {
  return makeCanvasTexture(640, 96, (ctx, w, h) => {
    ctx.clearRect(0, 0, w, h)
    ctx.fillStyle = "#aeb6d6"
    ctx.font = '600 22px "Geist Mono", monospace'
    ctx.textAlign = "center"
    ctx.fillText("VGA VIDEO IN", 172, 56)
    ctx.fillText("AC IN 100-240V", 476, 56)
  })
}

function createDeskTexture() {
  return makeCanvasTexture(512, 512, (ctx, w, h) => {
    const grad = ctx.createRadialGradient(w / 2, h / 2, 16, w / 2, h / 2, w / 2)
    grad.addColorStop(0, "#151a2e")
    grad.addColorStop(0.48, "#0a0d18")
    grad.addColorStop(1, "#04050b")
    ctx.fillStyle = grad
    ctx.fillRect(0, 0, w, h)

    // Soft contact shadow directly underneath the swivel pedestal base.
    ctx.save()
    ctx.translate(w / 2, h / 2)
    ctx.scale(1.18, 0.96)
    const ao = ctx.createRadialGradient(0, 0, 12, 0, 0, 56)
    ao.addColorStop(0, "rgba(1, 2, 5, 0.95)")
    ao.addColorStop(0.62, "rgba(1, 2, 6, 0.65)")
    ao.addColorStop(1, "rgba(1, 2, 6, 0)")
    ctx.fillStyle = ao
    ctx.beginPath()
    ctx.arc(0, 0, 56, 0, Math.PI * 2)
    ctx.fill()
    ctx.restore()
  })
}

// ---------------------------------------------------------------------------
// 3. Procedural geometry helpers
// ---------------------------------------------------------------------------

function createRoundedRectShape(width, height, radius) {
  const s = new THREE.Shape()
  const x = -width / 2
  const y = -height / 2
  s.moveTo(x + radius, y)
  s.lineTo(x + width - radius, y)
  s.quadraticCurveTo(x + width, y, x + width, y + radius)
  s.lineTo(x + width, y + height - radius)
  s.quadraticCurveTo(x + width, y + height, x + width - radius, y + height)
  s.lineTo(x + radius, y + height)
  s.quadraticCurveTo(x, y + height, x, y + height - radius)
  s.lineTo(x, y + radius)
  s.quadraticCurveTo(x, y, x + radius, y)
  return s
}

// Builds a rectangular frustum along the Z axis (front face at +depth/2, rear face at -depth/2).
function createTaperedHousing(frontW, frontH, backW, backH, depth) {
  const fhw = frontW / 2
  const fhh = frontH / 2
  const bhw = backW / 2
  const bhh = backH / 2
  const hz = depth / 2

  const vertices = new Float32Array([
    -fhw, -fhh,  hz, // 0 front bottom-left
     fhw, -fhh,  hz, // 1 front bottom-right
     fhw,  fhh,  hz, // 2 front top-right
    -fhw,  fhh,  hz, // 3 front top-left
    -bhw, -bhh, -hz, // 4 back bottom-left
     bhw, -bhh, -hz, // 5 back bottom-right
     bhw,  bhh, -hz, // 6 back top-right
    -bhw,  bhh, -hz, // 7 back top-left
  ])

  const indices = [
    0, 1, 2, 0, 2, 3, // front
    5, 4, 7, 5, 7, 6, // back
    4, 0, 3, 4, 3, 7, // left
    1, 5, 6, 1, 6, 2, // right
    3, 2, 6, 3, 6, 7, // top
    4, 5, 1, 4, 1, 0, // bottom
  ]

  const geo = new THREE.BufferGeometry()
  geo.setAttribute("position", new THREE.BufferAttribute(vertices, 3))
  geo.setIndex(indices)
  // Convert to non-indexed first so each tapered wall gets crisp flat face normals.
  const flatGeo = geo.toNonIndexed()
  flatGeo.computeVertexNormals()
  return flatGeo
}

// ---------------------------------------------------------------------------
// 4. Three.js WebGL + CSS3D scene setup
// ---------------------------------------------------------------------------

let glRenderer = null
let cssRenderer = null
let camera = null
let controls = null
let cssScreenSlot = null
let screenGlowLight = null
let haloMaterial = null
let deskBounceMaterial = null
let ledMaterial = null
let ledGlowLight = null
let inspectLight = null
let updateHardwareVisuals = null
const clickableBezelMeshes = []

// Camera transition state
let tween = null
let targetTween = null

function easeOutCubic(t) {
  return 1 - Math.pow(1 - t, 3)
}

function easeInOutQuart(t) {
  return t < 0.5 ? 8 * t * t * t * t : 1 - Math.pow(-2 * t + 2, 4) / 2
}

function markUserActive(snapBack = true) {
  lastActivityAt = performance.now()
  if (!idleActive) return
  idleActive = false
  idlePointerOrigin = null
  targetTween = null
  if (controls) controls.autoRotate = false

  const saved = idleReturn
  idleReturn = null
  if (!snapBack || !saved || !camera || !controls) return

  activeView = saved.view
  orbitOnlyMode = saved.orbitOnly
  stageEl.classList.toggle("orbit-locked", orbitOnlyMode)
  for (const button of viewButtons) {
    button.setAttribute("aria-pressed", String(button.dataset.view === activeView))
  }
  const preset = CAMERA_PRESETS[activeView]
  hintEl.textContent = preset ? preset.hint : "Camera moved away from the screen. Select Refocus terminal to return."
  refocusBtn.hidden = flatMode || activeView === "screen"

  // Flush residual auto-rotate delta with damping off before snapping back to saved pose.
  const prevDamping = controls.enableDamping
  controls.enableDamping = false
  controls.update()
  camera.position.copy(saved.pos)
  controls.target.copy(saved.target)
  controls.update()
  controls.enableDamping = prevDamping
  if (activeView === "screen" && powerOn && !flatMode) terminal.focus()
}

function isCameraOffScreenFocus() {
  if (!camera || !controls) return false
  if (activeView !== "screen" || idleActive || controls.autoRotate) return true
  const posDrift = camera.position.distanceTo(CAMERA_PRESETS.screen.pos)
  const targetDrift = controls.target.distanceTo(CAMERA_PRESETS.screen.target)
  return posDrift > 0.45 * U || targetDrift > 0.35 * U
}

function syncRefocusVisibility() {
  if (flatMode || introActive) {
    refocusBtn.hidden = true
    return
  }
  refocusBtn.hidden = !isCameraOffScreenFocus()
}

function startIdleOrbit(now) {
  if (!camera || !controls || flatMode || reducedMotion.matches) return
  idleActive = true
  idlePointerOrigin = null
  idleReturn = {
    pos: camera.position.clone(),
    target: controls.target.clone(),
    view: activeView,
    orbitOnly: orbitOnlyMode,
  }
  orbitOnlyMode = true
  stageEl.classList.add("orbit-locked")
  hintEl.textContent = "Idle orbit active · Move mouse or press a key to return"

  // Recenter orbit pivot smoothly while rotating directly from the current camera position.
  targetTween = {
    startTime: now,
    duration: 900,
    fromTarget: controls.target.clone(),
    toTarget: MONITOR_CENTER.clone(),
  }
  controls.autoRotateSpeed = 1.1
  controls.autoRotate = true
  syncRefocusVisibility()
}

function selectView(name, instant = false, duration = null, delayFrames = 0) {
  const preset = CAMERA_PRESETS[name]
  if (!preset) return
  markUserActive(false)
  targetTween = null
  activeView = name
  orbitOnlyMode = preset.orbitOnly
  stageEl.classList.toggle("orbit-locked", orbitOnlyMode)
  hintEl.textContent = preset.hint

  for (const button of viewButtons) {
    button.setAttribute("aria-pressed", String(button.dataset.view === name))
  }

  if (name === "screen") {
    refocusBtn.hidden = true
  } else if (!flatMode) {
    introActive = false
    blurTerminal()
    refocusBtn.hidden = false
  }

  if (!camera || !controls) return
  controls.autoRotate = false
  const shouldAutoRotate = Boolean(preset.autoRotate && !reducedMotion.matches)

  if (instant || reducedMotion.matches) {
    tween = null
    introActive = false
    camera.position.copy(preset.pos)
    controls.target.copy(preset.target)
    controls.autoRotate = shouldAutoRotate
    controls.autoRotateSpeed = 1.35
    controls.update()
  } else {
    // Interpolate in spherical coordinates around MONITOR_CENTER so opposite-side transitions circle around the casing.
    const fromSph = new THREE.Spherical().setFromVector3(camera.position.clone().sub(MONITOR_CENTER))
    const toSph = new THREE.Spherical().setFromVector3(preset.pos.clone().sub(MONITOR_CENTER))
    let dTheta = toSph.theta - fromSph.theta
    while (dTheta > Math.PI) dTheta -= Math.PI * 2
    while (dTheta < -Math.PI) dTheta += Math.PI * 2
    // Use a consistent right-side sweep when starting directly opposite (e.g. Rear specs -> Screen).
    if (Math.abs(Math.abs(dTheta) - Math.PI) < 0.03) dTheta = Math.PI

    const sweepAngle = Math.abs(dTheta)
    const computedDuration =
      duration !== null ? duration : Math.round(620 + (sweepAngle / Math.PI) * 440)
    const clearanceBoost = sweepAngle > 1.15 ? ((sweepAngle - 1.15) / (Math.PI - 1.15)) * 1.15 * U : 0

    tween = {
      startTime: null,
      delayFrames,
      duration: computedDuration,
      easing: computedDuration > 900 ? easeInOutQuart : easeOutCubic,
      enableAutoRotate: shouldAutoRotate,
      fromSph,
      toSph,
      dTheta,
      clearanceBoost,
      fromTarget: controls.target.clone(),
      toTarget: preset.target.clone(),
    }
  }
}

function playIntroSwing() {
  setBarState(true, true)
  if (!camera || !controls || reducedMotion.matches) {
    selectView("screen", true)
    barsIntroDone = true
    updateBarsFromPointer()
    return
  }
  introActive = true
  barsIntroDone = false
  refocusBtn.hidden = true
  camera.position.copy(INTRO_START.pos)
  controls.target.copy(INTRO_START.target)
  controls.update()
  // Wait two animation frames before timing starts so WebGL shader compilation never eats the swing.
  selectView("screen", false, 1750, 2)
}

function init3DScene() {
  try {
    glRenderer = new THREE.WebGLRenderer({ antialias: true, alpha: true, powerPreference: "high-performance" })
  } catch {
    return false
  }

  glRenderer.setPixelRatio(Math.min(window.devicePixelRatio, 2))
  glRenderer.setClearColor(0x000000, 0)
  glRenderer.toneMapping = THREE.ACESFilmicToneMapping
  glRenderer.toneMappingExposure = 1.05
  webglLayerEl.append(glRenderer.domElement)

  cssRenderer = new CSS3DRenderer()
  cssRenderer.domElement.style.position = "absolute"
  cssRenderer.domElement.style.inset = "0"
  cssLayerEl.append(cssRenderer.domElement)

  const glScene = new THREE.Scene()
  const cssScene = new THREE.Scene()

  camera = new THREE.PerspectiveCamera(34, 1, 20, 20000)
  camera.position.copy(CAMERA_PRESETS.screen.pos)

  controls = new OrbitControls(camera, stageEl)
  controls.enableDamping = true
  controls.dampingFactor = 0.08
  controls.enablePan = false
  controls.minDistance = 4.2 * U
  controls.maxDistance = 15.0 * U
  controls.minPolarAngle = 0.25
  controls.maxPolarAngle = Math.PI * 0.56
  controls.target.copy(CAMERA_PRESETS.screen.target)
  controls.update()

  controls.addEventListener("start", () => {
    tween = null
    targetTween = null
    if (introActive) {
      introActive = false
      startIntroBarFlyAway()
    }
    controls.autoRotate = false
    markUserActive(true)
  })

  // Lighting: dark room lit mainly by the CRT glow, plus subtle inspection fill on side/rear orbit
  glScene.add(new THREE.HemisphereLight(0x283566, 0x05060d, 0.58))

  const rimLight = new THREE.DirectionalLight(0xa3b7ff, 0.85)
  rimLight.position.copy(v3(-5.8, 7.6, -4.6))
  glScene.add(rimLight)

  const topSoftLight = new THREE.DirectionalLight(0xe0dacd, 0.34)
  topSoftLight.position.copy(v3(3.6, 6.8, 4.4))
  glScene.add(topSoftLight)

  screenGlowLight = new THREE.PointLight(0x5e7bff, 2.35, 12.2 * U, 0)
  screenGlowLight.position.copy(v3(0, SCREEN_Y, 2.15))
  glScene.add(screenGlowLight)

  inspectLight = new THREE.PointLight(0xf3f5ff, 0.22, 16 * U, 0)
  glScene.add(inspectLight)

  // Scale WebGL geometry by U so coordinates align 1:1 with CSS3DRenderer pixel units.
  const worldRoot = new THREE.Group()
  worldRoot.scale.setScalar(U)
  glScene.add(worldRoot)

  // Materials with lightweight pre-baked ABS plastic micro-grain
  const puttyMat = new THREE.MeshStandardMaterial({
    map: createPlasticGrainTexture(0xcbc5b5),
    roughness: 0.64,
    metalness: 0.04,
  })
  const puttyMidMat = new THREE.MeshStandardMaterial({
    map: createPlasticGrainTexture(0xbcb6a5),
    roughness: 0.7,
    metalness: 0.04,
  })
  const puttyDarkMat = new THREE.MeshStandardMaterial({
    map: createPlasticGrainTexture(0x9b9586),
    roughness: 0.76,
    metalness: 0.05,
  })
  const gasketMat = new THREE.MeshStandardMaterial({ color: 0x171b2a, roughness: 0.52, metalness: 0.12 })
  const ventMat = new THREE.MeshStandardMaterial({ color: 0x262830, roughness: 0.86, metalness: 0.05 })
  const cableMat = new THREE.MeshStandardMaterial({ color: 0x191b22, roughness: 0.72, metalness: 0.08 })
  const buttonMat = new THREE.MeshStandardMaterial({ color: 0xd9d4c6, roughness: 0.48, metalness: 0.06 })
  const powerButtonMat = new THREE.MeshStandardMaterial({ color: 0x3b4052, roughness: 0.45, metalness: 0.14 })
  const vgaBlueMat = new THREE.MeshStandardMaterial({ color: 0x2436d9, roughness: 0.42, metalness: 0.12 })
  const steelMat = new THREE.MeshStandardMaterial({ color: 0x9da4b0, roughness: 0.32, metalness: 0.74 })

  const monitor = new THREE.Group()
  worldRoot.add(monitor)

  // Cutout window punches alpha=0 through the mid-chassis so the CSS3D terminal shows cleanly
  const cutoutShape = createRoundedRectShape(SCREEN_W - 0.02, SCREEN_H - 0.02, 0.09)
  const cutoutGeo = new THREE.ShapeGeometry(cutoutShape, 12)
  const cutoutMat = new THREE.MeshBasicMaterial({
    color: 0x000000,
    opacity: 0,
    transparent: true,
    blending: THREE.NoBlending,
    side: THREE.FrontSide,
    depthWrite: true,
    depthTest: true,
  })
  const cutoutMesh = new THREE.Mesh(cutoutGeo, cutoutMat)
  cutoutMesh.position.set(0, SCREEN_Y, SCREEN_Z)
  cutoutMesh.renderOrder = 1
  monitor.add(cutoutMesh)

  // Front bezel frame (4 rounded bars sealing around the recessed screen opening)
  const bezelGroup = new THREE.Group()
  const addBezelBar = (w, h, d, x, y, z, mat = puttyMat) => {
    const mesh = new THREE.Mesh(new RoundedBoxGeometry(w, h, d, 4, 0.085), mat)
    mesh.position.set(x, y, z)
    mesh.renderOrder = 2
    bezelGroup.add(mesh)
    return mesh
  }
  addBezelBar(5.42, 0.50, 0.52, 0, 1.83, 1.16)   // top
  addBezelBar(5.42, 0.88, 0.52, 0, -1.66, 1.16)  // bottom chin
  addBezelBar(0.56, 3.04, 0.52, -2.43, 0.18, 1.16) // left
  addBezelBar(0.56, 3.04, 0.52, 2.43, 0.18, 1.16)  // right

  // Stepped inner bezel molding between outer putty housing and dark recessed CRT tube
  const trimOuter = createRoundedRectShape(SCREEN_W + 0.30, SCREEN_H + 0.30, 0.14)
  const trimHole = createRoundedRectShape(SCREEN_W + 0.14, SCREEN_H + 0.14, 0.11)
  trimOuter.holes.push(trimHole)
  const trimMesh = new THREE.Mesh(
    new THREE.ExtrudeGeometry(trimOuter, { depth: 0.05, bevelEnabled: false, curveSegments: 12 }),
    puttyDarkMat
  )
  trimMesh.position.set(0, SCREEN_Y, 1.385)
  trimMesh.renderOrder = 2
  bezelGroup.add(trimMesh)

  // Seamless extruded inner dark gasket framing the exact rounded CRT glass corners
  const gasketOuter = createRoundedRectShape(SCREEN_W + 0.18, SCREEN_H + 0.18, 0.12)
  const gasketHole = createRoundedRectShape(SCREEN_W - 0.03, SCREEN_H - 0.03, 0.09)
  gasketOuter.holes.push(gasketHole)
  const gasketMesh = new THREE.Mesh(
    new THREE.ExtrudeGeometry(gasketOuter, { depth: 0.25, bevelEnabled: false, curveSegments: 12 }),
    gasketMat
  )
  gasketMesh.position.set(0, SCREEN_Y, SCREEN_Z - 0.02)
  gasketMesh.renderOrder = 2
  bezelGroup.add(gasketMesh)
  monitor.add(bezelGroup)

  // Front chin details: decorative groove, CJSH brand plate, vent grille, RST/PWR buttons, power LED
  const chinGroove = new THREE.Mesh(new THREE.BoxGeometry(4.92, 0.035, 0.03), puttyDarkMat)
  chinGroove.position.set(0, -1.36, 1.415)
  chinGroove.renderOrder = 2
  monitor.add(chinGroove)

  const badgeMat = new THREE.MeshStandardMaterial({
    map: createFrontBadgeTexture(),
    roughness: 0.38,
    metalness: 0.14,
  })
  const badgeMesh = new THREE.Mesh(new THREE.BoxGeometry(0.95, 0.24, 0.03), badgeMat)
  badgeMesh.position.set(-1.82, -1.68, 1.425)
  badgeMesh.renderOrder = 2
  monitor.add(badgeMesh)

  for (let i = 0; i < 14; i++) {
    const slot = new THREE.Mesh(new THREE.BoxGeometry(0.026, 0.24, 0.02), ventMat)
    slot.position.set(-0.62 + i * 0.09, -1.68, 1.415)
    slot.renderOrder = 2
    monitor.add(slot)
  }

  // Recessed control well housing RST and PWR buttons
  const controlWell = new THREE.Mesh(new RoundedBoxGeometry(1.02, 0.25, 0.03, 2, 0.012), puttyDarkMat)
  controlWell.position.set(1.64, -1.64, 1.412)
  controlWell.renderOrder = 2
  monitor.add(controlWell)

  const addBezelButton = (x, w, mat, action, name) => {
    const mesh = new THREE.Mesh(new RoundedBoxGeometry(w, 0.17, 0.08, 3, 0.022), mat)
    mesh.position.set(x, -1.64, 1.434)
    mesh.renderOrder = 2
    mesh.userData = { action, name }
    monitor.add(mesh)
    clickableBezelMeshes.push(mesh)
  }
  addBezelButton(1.40, 0.30, buttonMat, () => {
    startSession()
    terminal.focus()
  }, "Restart")
  addBezelButton(1.88, 0.36, powerButtonMat, togglePower, "Power")

  const legendMat = new THREE.MeshBasicMaterial({
    map: createButtonLegendTexture(),
    transparent: true,
    depthWrite: false,
  })
  const legendPlane = new THREE.Mesh(new THREE.PlaneGeometry(1.10, 0.22), legendMat)
  legendPlane.position.set(1.64, -1.85, 1.428)
  legendPlane.renderOrder = 2
  monitor.add(legendPlane)

  const ledRing = new THREE.Mesh(new THREE.TorusGeometry(0.068, 0.015, 10, 24), gasketMat)
  ledRing.position.set(2.28, -1.64, 1.425)
  ledRing.renderOrder = 2
  monitor.add(ledRing)

  ledMaterial = new THREE.MeshStandardMaterial({
    color: 0xffd84d,
    emissive: 0xffd84d,
    emissiveIntensity: 1.6,
    roughness: 0.22,
  })
  const ledMesh = new THREE.Mesh(new THREE.SphereGeometry(0.052, 16, 16), ledMaterial)
  ledMesh.position.set(2.28, -1.64, 1.432)
  ledMesh.renderOrder = 2
  monitor.add(ledMesh)

  ledGlowLight = new THREE.PointLight(0xffd84d, 0.75, 1.8 * U, 0)
  ledGlowLight.position.copy(v3(2.28, -1.64, 1.56))
  glScene.add(ledGlowLight)

  // Mid chassis body behind the front bezel
  const midBody = new THREE.Mesh(new RoundedBoxGeometry(5.16, 3.92, 1.66, 4, 0.1), puttyMidMat)
  midBody.position.set(0, 0.0, 0.14)
  midBody.renderOrder = 0
  monitor.add(midBody)

  // Top cooling vents along the upper housing
  for (let row = 0; row < 2; row++) {
    for (let i = 0; i < 16; i++) {
      const vent = new THREE.Mesh(new THREE.BoxGeometry(0.18, 0.03, 0.42), ventMat)
      vent.position.set(-2.1 + i * 0.28, 1.965, -0.25 + row * 0.52)
      monitor.add(vent)
    }
  }

  // Tapered cathode-ray rear housing + flat rear cap
  const taper = new THREE.Mesh(createTaperedHousing(4.78, 3.58, 3.22, 2.58, 1.48), puttyMidMat)
  taper.position.set(0, 0.08, -1.40)
  monitor.add(taper)

  // Molded side cooling louvers flush along both tapered cathode walls
  const taperSlope = Math.atan2((4.78 - 3.22) / 2, 1.48)
  for (const side of [-1, 1]) {
    const louverGroup = new THREE.Group()
    louverGroup.position.set(side * 1.995, 0.56, -1.40)
    louverGroup.rotation.y = side * taperSlope
    for (let i = 0; i < 7; i++) {
      const slot = new THREE.Mesh(new THREE.BoxGeometry(0.035, 0.045, 0.86), ventMat)
      slot.position.set(0, i * 0.115 - 0.34, 0)
      louverGroup.add(slot)
    }
    monitor.add(louverGroup)
  }

  const rearCap = new THREE.Mesh(new RoundedBoxGeometry(3.26, 2.62, 0.26, 3, 0.06), puttyDarkMat)
  rearCap.position.set(0, 0.08, -2.18)
  monitor.add(rearCap)

  // Subtle dark-room atmospheric CRT glow halo radiating around the front silhouette
  const glowTex = createGlowHaloTexture()
  haloMaterial = new THREE.MeshBasicMaterial({
    map: glowTex,
    transparent: true,
    opacity: 0.28,
    blending: THREE.AdditiveBlending,
    depthWrite: false,
    side: THREE.FrontSide,
  })
  const haloPlane = new THREE.Mesh(new THREE.PlaneGeometry(10.6, 7.6), haloMaterial)
  haloPlane.position.set(0, SCREEN_Y, 0.90)
  monitor.add(haloPlane)

  // Spec labels mounted flush onto monitor housing surfaces
  const rearSpecMat = new THREE.MeshStandardMaterial({
    map: createRearSpecTexture(),
    roughness: 0.42,
    metalness: 0.16,
  })
  const rearSpecPlate = new THREE.Mesh(new THREE.PlaneGeometry(2.68, 1.76), rearSpecMat)
  rearSpecPlate.position.set(0, 0.34, -2.316)
  rearSpecPlate.rotation.y = Math.PI
  monitor.add(rearSpecPlate)

  const leftLabelMat = new THREE.MeshStandardMaterial({
    map: createLeftCautionTexture(),
    roughness: 0.55,
    metalness: 0.04,
  })
  const leftLabel = new THREE.Mesh(new THREE.PlaneGeometry(1.42, 1.02), leftLabelMat)
  leftLabel.position.set(-2.586, 0.22, 0.14)
  leftLabel.rotation.y = -Math.PI / 2
  monitor.add(leftLabel)

  const rightLabelMat = new THREE.MeshStandardMaterial({
    map: createRightGuideTexture(),
    roughness: 0.5,
    metalness: 0.06,
  })
  const rightLabel = new THREE.Mesh(new THREE.PlaneGeometry(1.42, 1.02), rightLabelMat)
  rightLabel.position.set(2.586, 0.22, 0.14)
  rightLabel.rotation.y = Math.PI / 2
  monitor.add(rightLabel)

  // Rear recessed I/O bay + IEC power plug + DE-15 VGA plug + trailing cables
  const ioBay = new THREE.Mesh(new THREE.BoxGeometry(2.15, 0.54, 0.08), ventMat)
  ioBay.position.set(0, -0.84, -2.29)
  monitor.add(ioBay)

  const ioLegend = new THREE.Mesh(
    new THREE.PlaneGeometry(2.05, 0.28),
    new THREE.MeshBasicMaterial({ map: createIoLegendTexture(), transparent: true, depthWrite: false })
  )
  ioLegend.position.set(0, -0.66, -2.336)
  ioLegend.rotation.y = Math.PI
  monitor.add(ioLegend)

  const iecPlug = new THREE.Mesh(new THREE.BoxGeometry(0.42, 0.24, 0.26), cableMat)
  iecPlug.position.set(-0.52, -0.90, -2.42)
  monitor.add(iecPlug)

  const iecBoot = new THREE.Mesh(new THREE.CylinderGeometry(0.062, 0.085, 0.16, 12), cableMat)
  iecBoot.rotation.x = Math.PI / 2
  iecBoot.position.set(-0.52, -0.90, -2.60)
  monitor.add(iecBoot)

  const vgaHood = new THREE.Mesh(new THREE.BoxGeometry(0.46, 0.22, 0.30), vgaBlueMat)
  vgaHood.position.set(0.48, -0.90, -2.44)
  monitor.add(vgaHood)

  const vgaBoot = new THREE.Mesh(new THREE.CylinderGeometry(0.052, 0.078, 0.16, 12), cableMat)
  vgaBoot.rotation.x = Math.PI / 2
  vgaBoot.position.set(0.48, -0.90, -2.63)
  monitor.add(vgaBoot)

  for (const offset of [-0.28, 0.28]) {
    const screw = new THREE.Mesh(new THREE.CylinderGeometry(0.032, 0.032, 0.18, 10), steelMat)
    screw.rotation.x = Math.PI / 2
    screw.position.set(0.48 + offset, -0.90, -2.38)
    monitor.add(screw)
  }

  const powerCurve = new THREE.CatmullRomCurve3([
    new THREE.Vector3(-0.52, -0.90, -2.54),
    new THREE.Vector3(-0.56, -1.32, -3.15),
    new THREE.Vector3(-0.78, -2.66, -3.65),
    new THREE.Vector3(-1.35, -2.68, -5.8),
  ])
  monitor.add(new THREE.Mesh(new THREE.TubeGeometry(powerCurve, 28, 0.052, 10, false), cableMat))

  const vgaCurve = new THREE.CatmullRomCurve3([
    new THREE.Vector3(0.48, -0.90, -2.58),
    new THREE.Vector3(0.56, -1.36, -3.28),
    new THREE.Vector3(0.92, -2.66, -3.8),
    new THREE.Vector3(1.55, -2.68, -5.9),
  ])
  monitor.add(new THREE.Mesh(new THREE.TubeGeometry(vgaCurve, 28, 0.044, 10, false), cableMat))

  // Tilt-swivel pedestal stand
  const neck = new THREE.Mesh(new THREE.CylinderGeometry(0.92, 1.18, 0.44, 28), puttyDarkMat)
  neck.position.set(0, -2.20, -0.15)
  monitor.add(neck)

  const swivelBase = new THREE.Mesh(new RoundedBoxGeometry(3.65, 0.24, 3.05, 4, 0.08), puttyMidMat)
  swivelBase.position.set(0, -2.54, 0.0)
  monitor.add(swivelBase)

  // Dark room desk surface (radial fade merges smoothly into the surrounding void)
  const desk = new THREE.Mesh(
    new THREE.PlaneGeometry(34, 34),
    new THREE.MeshStandardMaterial({
      map: createDeskTexture(),
      roughness: 0.88,
      metalness: 0.06,
    })
  )
  desk.rotation.x = -Math.PI / 2
  desk.position.y = -2.67
  worldRoot.add(desk)

  // Soft cobalt screen reflection pool on the dark desk directly in front of the CRT
  deskBounceMaterial = new THREE.MeshBasicMaterial({
    map: glowTex,
    transparent: true,
    opacity: 0.22,
    blending: THREE.AdditiveBlending,
    depthWrite: false,
  })
  const deskBounce = new THREE.Mesh(new THREE.PlaneGeometry(7.8, 5.2), deskBounceMaterial)
  deskBounce.rotation.x = -Math.PI / 2
  deskBounce.position.set(0, -2.655, 2.35)
  worldRoot.add(deskBounce)

  // Mount live terminal DOM inside a dedicated CSS3D slot aligned with the glass cutout
  cssScreenSlot = document.createElement("div")
  cssScreenSlot.style.width = `${SCREEN_PX_W}px`
  cssScreenSlot.style.height = `${SCREEN_PX_H}px`
  cssScreenSlot.append(screenShellEl)

  const cssScreenObj = new CSS3DObject(cssScreenSlot)
  cssScreenObj.position.copy(v3(0, SCREEN_Y, SCREEN_Z))
  cssScene.add(cssScreenObj)

  // Hardware bezel button click raycasting (and unfocus terminal when clicking dark room/bezel)
  const raycaster = new THREE.Raycaster()
  const pointerDownPos = new THREE.Vector2()
  stageEl.addEventListener("pointerdown", event => {
    pointerDownPos.set(event.clientX, event.clientY)
    blurTerminal()
  })
  stageEl.addEventListener("pointerup", event => {
    if (flatMode) return
    const moved = Math.hypot(event.clientX - pointerDownPos.x, event.clientY - pointerDownPos.y)
    if (moved > 6) return
    const rect = stageEl.getBoundingClientRect()
    const ndc = new THREE.Vector2(
      ((event.clientX - rect.left) / rect.width) * 2 - 1,
      -((event.clientY - rect.top) / rect.height) * 2 + 1
    )
    raycaster.setFromCamera(ndc, camera)
    const hit = raycaster.intersectObjects(clickableBezelMeshes, false)[0]
    if (hit?.object?.userData?.action) {
      hit.object.userData.action()
    }
  })

  updateHardwareVisuals = () => {
    if (!screenGlowLight || !ledMaterial || !ledGlowLight) return
    screenGlowLight.intensity = powerOn ? 2.35 : 0.0
    if (haloMaterial) haloMaterial.opacity = powerOn ? 0.28 : 0.0
    if (deskBounceMaterial) deskBounceMaterial.opacity = powerOn ? 0.22 : 0.0
    const colors = {
      booting: 0xffd84d,
      ready: 0x6fdc8c,
      stopped: 0x48506f,
      error: 0xff6f7d,
      off: 0x222634,
    }
    const state = powerOn ? vmState : "off"
    const hex = colors[state] ?? colors.off
    ledMaterial.color.setHex(hex)
    ledMaterial.emissive.setHex(hex)
    ledMaterial.emissiveIntensity = state === "off" || state === "stopped" ? 0.1 : 1.7
    ledGlowLight.color.setHex(hex)
    ledGlowLight.intensity = state === "off" || state === "stopped" ? 0.0 : 0.75
  }

  function resize() {
    if (flatMode) return
    const width = stageEl.clientWidth
    const height = stageEl.clientHeight
    if (!width || !height) return
    camera.aspect = width / height
    camera.updateProjectionMatrix()
    glRenderer.setSize(width, height)
    cssRenderer.setSize(width, height)
  }

  new ResizeObserver(resize).observe(stageEl)
  resize()

  const screenNormal = new THREE.Vector3(0, 0, 1)
  const screenCenter = v3(0, SCREEN_Y, SCREEN_Z)
  const toCamera = new THREE.Vector3()
  const lightOffset = v3(0.4, 0.8, 0.0)
  const tmpTarget = new THREE.Vector3()
  const flyForward = new THREE.Vector3()
  const flyRight = new THREE.Vector3()
  const flyMove = new THREE.Vector3()
  const prevCamPos = new THREE.Vector3()
  const worldUp = new THREE.Vector3(0, 1, 0)
  let lastFrameAt = performance.now()

  function isInsideMonitorBounds(pos) {
    return (
      Math.abs(pos.x) < 3.05 * U &&
      pos.y > -2.62 * U &&
      pos.y < 2.32 * U &&
      pos.z > -2.72 * U &&
      pos.z < 1.82 * U
    )
  }

  function animate(now) {
    requestAnimationFrame(animate)
    const dt = Math.min(0.05, Math.max(0.001, (now - lastFrameAt) / 1000))
    lastFrameAt = now
    if (flatMode) return

    // Free-fly camera movement with WASD / Arrow keys (+ E/Q elevation) while unfocused from terminal.
    if (heldFlyKeys.size > 0 && !isTerminalFocused()) {
      const fwd =
        (heldFlyKeys.has("KeyW") || heldFlyKeys.has("ArrowUp") ? 1 : 0) -
        (heldFlyKeys.has("KeyS") || heldFlyKeys.has("ArrowDown") ? 1 : 0)
      const strafe =
        (heldFlyKeys.has("KeyD") || heldFlyKeys.has("ArrowRight") ? 1 : 0) -
        (heldFlyKeys.has("KeyA") || heldFlyKeys.has("ArrowLeft") ? 1 : 0)
      const elev =
        (heldFlyKeys.has("KeyE") || heldFlyKeys.has("Space") ? 1 : 0) -
        (heldFlyKeys.has("KeyQ") || heldFlyKeys.has("ShiftLeft") || heldFlyKeys.has("ShiftRight") ? 1 : 0)

      if (fwd !== 0 || strafe !== 0 || elev !== 0) {
        tween = null
        targetTween = null
        if (introActive) {
          introActive = false
          startIntroBarFlyAway()
        }
        controls.autoRotate = false
        lastActivityAt = now

        camera.getWorldDirection(flyForward).normalize()
        flyRight.crossVectors(flyForward, worldUp).normalize()
        flyMove.set(0, 0, 0)
        if (fwd !== 0) flyMove.addScaledVector(flyForward, fwd)
        if (strafe !== 0) flyMove.addScaledVector(flyRight, strafe)
        if (elev !== 0) flyMove.addScaledVector(worldUp, elev)

        if (flyMove.lengthSq() > 0) {
          flyMove.normalize().multiplyScalar(5.8 * U * dt)
          prevCamPos.copy(camera.position)
          camera.position.add(flyMove)

          // Keep camera above desk, within the dark room, and outside the CRT housing.
          if (camera.position.y < -2.15 * U) camera.position.y = -2.15 * U
          if (camera.position.y > 7.5 * U) camera.position.y = 7.5 * U
          if (camera.position.distanceTo(MONITOR_CENTER) > 17.5 * U) {
            camera.position.sub(MONITOR_CENTER).setLength(17.5 * U).add(MONITOR_CENTER)
          }
          if (isInsideMonitorBounds(camera.position)) {
            camera.position.copy(prevCamPos)
          } else {
            const actualDelta = camera.position.clone().sub(prevCamPos)
            controls.target.add(actualDelta)
          }
        }
      }
    }

    if (tween) {
      if (tween.delayFrames > 0) {
        tween.delayFrames -= 1
      } else {
        if (tween.startTime === null) tween.startTime = now
        const progress = Math.min(1, (now - tween.startTime) / tween.duration)
        const eased = (tween.easing || easeOutCubic)(progress)
        const arcBump = Math.sin(Math.PI * eased)
        const radius =
          THREE.MathUtils.lerp(tween.fromSph.radius, tween.toSph.radius, eased) +
          tween.clearanceBoost * arcBump
        const phi = THREE.MathUtils.lerp(tween.fromSph.phi, tween.toSph.phi, eased)
        const theta = tween.fromSph.theta + tween.dTheta * eased
        camera.position.setFromSphericalCoords(radius, phi, theta).add(MONITOR_CENTER)

        tmpTarget.lerpVectors(tween.fromTarget, tween.toTarget, eased)
        if (tween.clearanceBoost > 0) {
          tmpTarget.lerp(MONITOR_CENTER, arcBump * 0.55)
        }
        controls.target.copy(tmpTarget)
        // Fly both bars away in sync as the intro camera accelerates into screen focus.
        if (introActive && !barsIntroDone && progress >= 0.30) {
          startIntroBarFlyAway()
        }
        if (progress >= 1) {
          const startOrbit = tween.enableAutoRotate
          const wasIntro = introActive
          tween = null
          introActive = false
          if (wasIntro) {
            lastActivityAt = now
            startIntroBarFlyAway()
          }
          if (startOrbit) {
            controls.autoRotateSpeed = 1.35
            controls.autoRotate = true
          }
        }
      }
    }

    if (targetTween) {
      const progress = Math.min(1, (now - targetTween.startTime) / targetTween.duration)
      controls.target.lerpVectors(targetTween.fromTarget, targetTween.toTarget, easeOutCubic(progress))
      if (progress >= 1) targetTween = null
    }

    // Begin idle orbit from the current camera angle when the user stays inactive.
    if (
      !idleActive &&
      !introActive &&
      !tween &&
      !controls.autoRotate &&
      vmState === "ready" &&
      !document.hidden &&
      !reducedMotion.matches &&
      now - lastActivityAt >= IDLE_MS
    ) {
      startIdleOrbit(now)
    }

    controls.update()

    // Keep Refocus terminal visible whenever the camera is not focused on the screen.
    if (!introActive && !tween) {
      const offFocus = isCameraOffScreenFocus()
      if (refocusBtn.hidden === offFocus) {
        refocusBtn.hidden = !offFocus
      }
      if (!idleActive && offFocus && activeView === "screen") {
        activeView = ""
        for (const button of viewButtons) button.setAttribute("aria-pressed", "false")
        hintEl.textContent = "Camera moved away from the screen · Select Refocus terminal to return"
      }
    }

    // Pulse power LED while Linux boots
    if (powerOn && vmState === "booting") {
      const pulse = 0.55 + 0.45 * Math.sin(now * 0.008)
      ledMaterial.emissiveIntensity = 0.4 + pulse * 1.6
      ledGlowLight.intensity = 0.2 + pulse * 0.55
    }

    // Check whether camera faces the front glass so rear/side drags never hit the hidden DOM screen
    toCamera.copy(camera.position).sub(screenCenter).normalize()
    const frontDot = toCamera.dot(screenNormal)
    const screenVisible = frontDot > 0.04
    screenShellEl.style.visibility = screenVisible ? "visible" : "hidden"
    screenShellEl.style.pointerEvents = screenVisible && !orbitOnlyMode && powerOn ? "auto" : "none"

    // Illuminate side and rear spec labels gently as the user orbits away from the glowing front
    inspectLight.position.copy(camera.position).add(lightOffset)
    const rearFactor = THREE.MathUtils.clamp(1 - Math.max(0, frontDot), 0, 1)
    inspectLight.intensity = 0.25 + rearFactor * 1.85

    cssRenderer.render(cssScene, camera)
    glRenderer.render(glScene, camera)
  }

  requestAnimationFrame(animate)
  return true
}

// ---------------------------------------------------------------------------
// 5. Mode switching (3D CRT <-> Flat view without restarting Linux)
// ---------------------------------------------------------------------------

function setFlatMode(enabled) {
  flatMode = enabled || !sceneReady
  document.body.classList.toggle("flat-mode", flatMode)
  flatStageEl.hidden = !flatMode
  flatBtn.setAttribute("aria-pressed", String(flatMode))
  flatBtn.textContent = flatMode ? "3D CRT view" : "Flat view"

  if (flatMode) {
    screenShellEl.classList.remove("flashing")
    heldFlyKeys.clear()
    markUserActive(false)
    if (controls) controls.autoRotate = false
    refocusBtn.hidden = true
    setBarState(true, true)
    screenShellEl.style.visibility = "visible"
    screenShellEl.style.pointerEvents = "auto"
    flatHostEl.append(screenShellEl)
    flatStatusSlotEl.append(statusEl)
  } else if (cssScreenSlot) {
    cssScreenSlot.append(screenShellEl)
    statusGroupEl.append(statusEl)
    updateBarsFromPointer()
    syncRefocusVisibility()
    requestAnimationFrame(() => {
      const width = stageEl.clientWidth
      const height = stageEl.clientHeight
      if (width && height) {
        camera.aspect = width / height
        camera.updateProjectionMatrix()
        glRenderer.setSize(width, height)
        cssRenderer.setSize(width, height)
      }
    })
  }

  requestAnimationFrame(() => {
    fit.fit()
    if (powerOn) terminal.focus()
  })
}

for (const button of viewButtons) {
  button.addEventListener("click", event => {
    if (event.detail > 0) button.blur()
    if (flatMode) setFlatMode(false)
    selectView(button.dataset.view)
  })
}

flatBtn.addEventListener("click", event => {
  if (event.detail > 0) flatBtn.blur()
  if (!sceneReady) return
  setFlatMode(!flatMode)
})

window.addEventListener("pointermove", event => {
  pointerY = event.clientY
  updateBarsFromPointer(pointerY)
  if (!idleActive) {
    lastActivityAt = performance.now()
    return
  }
  if (!idlePointerOrigin) {
    idlePointerOrigin = { x: event.clientX, y: event.clientY }
    return
  }
  if (Math.hypot(event.clientX - idlePointerOrigin.x, event.clientY - idlePointerOrigin.y) >= 8) {
    markUserActive(true)
  }
}, { passive: true })

document.addEventListener("pointerleave", () => {
  pointerY = -1
  updateBarsFromPointer(-1)
})

for (const type of ["pointerdown", "wheel", "touchstart"]) {
  window.addEventListener(type, () => markUserActive(true), { passive: true })
}

document.addEventListener("visibilitychange", () => {
  if (!document.hidden) lastActivityAt = performance.now()
})

window.addEventListener("blur", () => {
  heldFlyKeys.clear()
})

window.addEventListener("keyup", event => {
  heldFlyKeys.delete(event.code)
})

window.addEventListener("keydown", event => {
  if (idleActive) {
    markUserActive(true)
    return
  }
  lastActivityAt = performance.now()
  if (event.key === "Escape" && !flatMode) {
    heldFlyKeys.clear()
    if (isTerminalFocused()) {
      blurTerminal()
      return
    }
    if (activeView !== "screen") selectView("screen")
    else selectView("orbit")
    return
  }
  if (
    !flatMode &&
    !isTerminalFocused() &&
    !event.ctrlKey &&
    !event.metaKey &&
    !event.altKey &&
    FLY_KEYS.has(event.code)
  ) {
    event.preventDefault()
    heldFlyKeys.add(event.code)
  }
})

// Initialize scene (default to flat view only when WebGL is unavailable, viewport is narrow, or reduced motion is requested)
sceneReady = init3DScene()
if (!sceneReady) {
  flatBtn.disabled = true
  flatBtn.title = "WebGL is unavailable in this browser."
}

const forceFlat = !sceneReady || narrowViewport.matches || (reducedMotion.matches && !location.search.includes("3d=1"))
setFlatMode(forceFlat)
if (!forceFlat) playIntroSwing()

fit.fit()
startSession()
