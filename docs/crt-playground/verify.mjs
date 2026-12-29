// Self-check for the standalone 3D CRT playground page.
// Runs serve.mjs, verifies live cjsh inside the 3D CRT, checks view switches,
// and writes screenshots when --shots <dir> is provided.

import { spawn } from "node:child_process"
import fs from "node:fs"
import path from "node:path"
import { createRequire } from "node:module"
import { fileURLToPath } from "node:url"

const root = path.dirname(fileURLToPath(import.meta.url))
const require = createRequire(path.resolve(root, "../../tests/docs/package.json"))
const { chromium } = require("playwright")

const shotsIndex = process.argv.indexOf("--shots")
const shotsDir = shotsIndex >= 0 ? process.argv[shotsIndex + 1] : null
if (shotsDir) fs.mkdirSync(shotsDir, { recursive: true })

const port = 4179
const server = spawn(process.execPath, [path.join(root, "serve.mjs")], {
  env: { ...process.env, PORT: String(port) },
  stdio: ["ignore", "pipe", "pipe"],
})

await new Promise((resolve, reject) => {
  const timer = setTimeout(() => reject(new Error("Timed out waiting for serve.mjs")), 5000)
  server.stdout.on("data", chunk => {
    if (String(chunk).includes("CRT playground ready")) {
      clearTimeout(timer)
      resolve()
    }
  })
  server.stderr.on("data", chunk => process.stderr.write(chunk))
  server.once("exit", code => reject(new Error(`serve.mjs exited early with code ${code}`)))
})

const errors = []
let browser
try {
  browser = await chromium.launch({
    args: ["--use-gl=angle", "--use-angle=swiftshader", "--enable-webgl", "--ignore-gpu-blocklist"],
  })
  const context = await browser.newContext({
    viewport: { width: 1440, height: 900 },
    reducedMotion: "no-preference",
  })
  const page = await context.newPage()
  page.on("pageerror", err => errors.push(`pageerror: ${err.message}`))
  page.on("console", msg => {
    if (msg.type() === "error") errors.push(`console.error: ${msg.text()}`)
  })

  const tNav = Date.now()
  await page.goto(`http://127.0.0.1:${port}/?idle=10`, { waitUntil: "commit", timeout: 45_000 })
  await page.waitForSelector(".crt-screen-shell .screen", { timeout: 30_000 })

  const shot = async name => {
    if (!shotsDir) return
    await page.screenshot({ path: path.join(shotsDir, name), animations: "allow" })
  }

  // Capture mid-swing establishing frame while both bars are open during initial load.
  await page.waitForTimeout(350)
  const topOpenInit = await page.locator(".hud-top").getAttribute("data-open")
  const bottomOpenInit = await page.locator(".hud-bottom").getAttribute("data-open")
  if (topOpenInit !== "true" || bottomOpenInit !== "true") {
    throw new Error(`Expected bars open during intro swing, got top=${topOpenInit}, bottom=${bottomOpenInit}`)
  }
  await shot("00-intro-swing.png")

  // Wait for Linux snapshot restore and cjsh v2.2.2 startup banner.
  await page.waitForFunction(
    () => {
      const txt = document.querySelector(".screen")?.textContent || ""
      return (
        document.querySelector(".status")?.textContent?.includes("cjsh runs in this page") &&
        txt.includes("v2.2.2") &&
        txt.includes("Started in ") &&
        !txt.includes("no version found")
      )
    },
    null,
    { timeout: 30_000 }
  )
  const bootMs = Date.now() - tNav
  const bootBanner = await page.locator(".screen").textContent()
  const startedMatch = bootBanner.match(/Started in [0-9.]+[a-zμ]+/i)
  console.log(`Browser boot ready in ${bootMs}ms (${startedMatch?.[0] || "unknown"})`)
  // Wait for both bars to tuck away into their edge reveal tabs.
  await page.waitForFunction(
    () =>
      document.querySelector(".hud-top")?.dataset.open === "false" &&
      document.querySelector(".hud-bottom")?.dataset.open === "false",
    null,
    { timeout: 8000 }
  )

  // Reset idle timer right before clicking so software-rendered boot time never triggers ?idle=6 early.
  await page.mouse.move(720, 450)
  await page.mouse.move(732, 450)

  // Verify the CSS3D screen stays layout-stable and accepts a standard locator click.
  await page.locator(".crt-screen-shell .screen").click()
  await page.keyboard.type('echo "CRT96-$(uname -s)"')
  await page.keyboard.press("Enter")
  await page.waitForFunction(
    () => document.querySelector(".screen")?.textContent?.includes("CRT96-Linux"),
    null,
    { timeout: 15_000 }
  )
  await page.waitForTimeout(350)

  await shot("01-screen.png")

  if (await page.locator(".refocus").isVisible()) {
    throw new Error("Expected Refocus terminal to stay hidden while focused on the screen.")
  }

  for (const [view, file] of [
    ["left", "02-left.png"],
    ["rear", "03-rear.png"],
    ["right", "04-right.png"],
    ["orbit", "05-orbit.png"],
  ]) {
    // Move pointer near top edge to slide the top menu back into view.
    await page.mouse.move(720, 12)
    await page.waitForFunction(() => document.querySelector(".hud-top")?.dataset.open === "true", null, { timeout: 3000 })
    await page.locator(`.camera-bar button[data-view="${view}"]`).click()
    // Move pointer back to center so the bars tuck away while Refocus terminal stays visible.
    await page.mouse.move(720, 450)
    await page.waitForTimeout(1250)
    const barsHidden = await page.evaluate(
      () =>
        document.querySelector(".hud-top")?.dataset.open === "false" &&
        document.querySelector(".hud-bottom")?.dataset.open === "false"
    )
    if (!barsHidden) {
      throw new Error(`Expected bars to auto-hide after moving pointer away in ${view} view.`)
    }
    if (!(await page.locator(".refocus").isVisible())) {
      throw new Error(`Expected Refocus terminal to remain visible in ${view} view even with bars hidden.`)
    }
    await shot(file)
  }

  const getCameraTransform = () =>
    page.locator(".css3d-layer > div > div > div").evaluate(el => el.style.transform)

  // Verify Orbit continuously rotates the camera after transitioning.
  const orbitTransformA = await getCameraTransform()
  await page.waitForTimeout(550)
  const orbitTransformB = await getCameraTransform()
  if (orbitTransformA === orbitTransformB) {
    throw new Error("Expected Orbit view to continuously rotate the camera.")
  }

  // Verify Refocus terminal from Rear specs circles around the monitor instead of flying through it.
  await page.mouse.move(720, 12)
  await page.waitForFunction(() => document.querySelector(".hud-top")?.dataset.open === "true", null, { timeout: 3000 })
  await page.locator('.camera-bar button[data-view="rear"]').click()
  await page.mouse.move(720, 450)
  await page.waitForTimeout(1300)
  await page.locator(".refocus").click()
  await page.waitForTimeout(480)
  await shot("05b-refocus-arc.png")
  await page.waitForTimeout(1300)
  const preIdleTransform = await getCameraTransform()
  if (await page.locator(".refocus").isVisible()) {
    throw new Error("Expected Refocus terminal to hide after refocusing the terminal.")
  }

  // Wait for idle orbit (?idle=10), confirm Refocus terminal appears and camera rotates, then unidle and confirm exact snap-back.
  await page.waitForFunction(
    () => document.querySelector(".hud-hint")?.textContent?.includes("Idle orbit active"),
    null,
    { timeout: 16_000 }
  )
  await page.waitForTimeout(700)
  if (!(await page.locator(".refocus").isVisible())) {
    throw new Error("Expected Refocus terminal to be visible during idle orbit.")
  }
  const midIdleTransform = await getCameraTransform()
  if (midIdleTransform === preIdleTransform) {
    throw new Error("Expected idle orbit to rotate the camera.")
  }
  await page.mouse.move(400, 400)
  await page.mouse.move(440, 400)
  await page.waitForTimeout(250)
  const postIdleTransform = await getCameraTransform()
  const parseNums = str => (str.match(/-?\d+(?:\.\d+)?(?:e[+-]?\d+)?/gi) || []).map(Number)
  const aNums = parseNums(preIdleTransform)
  const bNums = parseNums(postIdleTransform)
  const maxDiff = aNums.reduce((m, v, i) => Math.max(m, Math.abs(v - (bNums[i] ?? 0))), 0)
  if (aNums.length === 0 || aNums.length !== bNums.length || maxDiff > 2.5) {
    throw new Error(`Expected unidle to snap camera back (maxDiff=${maxDiff}).`)
  }

  // Unfocus terminal by clicking the dark room, then verify WASD and Arrow keys fly the camera.
  await page.mouse.click(100, 420)
  const beforeFly = await getCameraTransform()
  await page.keyboard.down("KeyD")
  await page.waitForTimeout(550)
  await page.keyboard.up("KeyD")
  const afterWasd = await getCameraTransform()
  if (afterWasd === beforeFly) {
    throw new Error("Expected WASD flight key (D) to move the camera when unfocused from terminal.")
  }
  await page.keyboard.down("ArrowUp")
  await page.waitForTimeout(550)
  await page.keyboard.up("ArrowUp")
  const afterArrow = await getCameraTransform()
  if (afterArrow === afterWasd) {
    throw new Error("Expected ArrowUp alternate flight key to move the camera when unfocused from terminal.")
  }
  if (!(await page.locator(".refocus").isVisible())) {
    throw new Error("Expected Refocus terminal to appear after flying away with keyboard.")
  }
  await page.locator(".refocus").click()
  await page.waitForTimeout(1050)

  // Drag the dark room outside the monitor to verify manual orbit reveals Refocus terminal.
  await page.mouse.move(110, 420)
  await page.mouse.down()
  await page.mouse.move(280, 350, { steps: 8 })
  await page.mouse.up()
  await page.waitForTimeout(350)
  if (!(await page.locator(".refocus").isVisible())) {
    throw new Error("Expected Refocus terminal to appear after manually dragging the camera.")
  }
  await page.locator(".refocus").click()
  await page.waitForTimeout(850)

  // Reveal top bar via edge proximity, toggle Flat view, and verify running session stays intact.
  await page.mouse.move(720, 12)
  await page.waitForFunction(() => document.querySelector(".hud-top")?.dataset.open === "true", null, { timeout: 3000 })
  await page.locator(".toggle-flat").click()
  await page.waitForTimeout(350)
  const flatText = await page.locator(".screen").textContent()
  const flatBox = await page.locator(".screen").boundingBox()
  if (!flatText.includes("CRT96-Linux") || !flatBox || flatBox.height < 350) {
    throw new Error(`Flat view failed check: text ok=${flatText.includes("CRT96-Linux")}, box=${JSON.stringify(flatBox)}`)
  }
  await shot("06-flat.png")

  // Verify instant in-memory snapshot Restart in Flat view restores a fresh cjsh session.
  const tRestart = Date.now()
  await page.locator(".flat-restart").click()
  await page.waitForFunction(
    () => {
      const txt = document.querySelector(".screen")?.textContent || ""
      return (
        document.querySelector(".status")?.textContent?.includes("cjsh runs in this page") &&
        txt.includes("Started in ") &&
        !txt.includes("CRT96-Linux")
      )
    },
    null,
    { timeout: 15_000 }
  )
  console.log(`In-memory snapshot restart ready in ${Date.now() - tRestart}ms`)

  // Switch back to 3D CRT.
  await page.locator(".toggle-flat").click()
  await page.waitForTimeout(450)

  // Verify Formal docs link returns HTTP 200.
  const docsResponse = await page.request.get(`http://127.0.0.1:${port}/docs/`)
  if (docsResponse.status() !== 200) {
    throw new Error(`Expected /docs/ to return 200, received ${docsResponse.status()}`)
  }

  if (errors.length > 0) {
    throw new Error(`Browser errors detected:\n${errors.join("\n")}`)
  }
  console.log("Verified 3D CRT playground: startup time, intro swing, auto-hiding bars, always-visible Refocus, Orbit, idle snap-back, flat mode, and /docs/.")
} finally {
  await browser?.close()
  server.kill()
}
