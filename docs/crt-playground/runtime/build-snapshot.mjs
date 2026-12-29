// Builds a pre-booted v86 VM snapshot (runtime/state.v86zst) paused right before
// cjsh -U executes, eliminating SeaBIOS, Linux kernel, and initrd boot latency.
// Usage: node build-snapshot.mjs [path/to/cjsh-release-binary]

import fs from "node:fs"
import os from "node:os"
import path from "node:path"
import zlib from "node:zlib"
import { execFileSync } from "node:child_process"
import { fileURLToPath } from "node:url"

const root = path.dirname(fileURLToPath(import.meta.url))
const srcRuntime = path.resolve(root, "../../src/assets/playground/runtime")
const outRuntime = root
const { V86 } = await import(path.join(srcRuntime, "libv86.mjs"))

const MEMORY_BYTES = 80 * 1024 * 1024
const cjshOverridePath = process.argv[2] || null

const INIT_SCRIPT = `#!/bin/sh
set -e
export PATH=/bin
/bin/busybox --install -s /bin
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts
chmod 1777 /tmp
chown -R 1000:1000 /home/web_user
chmod 600 /home/web_user/.cache/cjsh/history.txt
mkdir -p /home/web_user/.cache/cjsh/generated_completions
chown 1000:1000 /home/web_user/.cache/cjsh/generated_completions
cd /home/web_user
export TERM=xterm-256color COLORTERM=truecolor CJSH_SHOW_CREATED=1

# Signal host that Linux is ready for snapshot capture, then sleep until host sends a wake byte.
printf R >/dev/ttyS0
dd if=/dev/hvc0 bs=1 count=1 >/dev/null 2>&1

setsid sh -c '
    exec </dev/hvc0 >/dev/hvc0 2>&1
    HOME=/home/web_user USER=web_user LOGNAME=web_user SHELL=/bin/cjsh setuidgid web_user /bin/cjsh -U
    printf E >/dev/ttyS0
'
poweroff -f
`

function buildUncompressedInitrd() {
  const baseInitrdPath = fs.existsSync(path.join(outRuntime, "initrd.gz"))
    ? path.join(outRuntime, "initrd.gz")
    : path.join(srcRuntime, "initrd.gz")
  const raw = zlib.gunzipSync(fs.readFileSync(baseInitrdPath))
  const cjshBin = cjshOverridePath ? fs.readFileSync(cjshOverridePath) : null
  const chunks = []
  let i = 0
  let patchedInit = false
  let patchedCjsh = !cjshBin

  while (i < raw.length) {
    if (raw.subarray(i, i + 6).toString("ascii") !== "070701") {
      throw new Error(`Invalid cpio magic at offset ${i}`)
    }
    const hdr = Buffer.from(raw.subarray(i, i + 110))
    const fsSize = parseInt(hdr.subarray(54, 62).toString("ascii"), 16)
    const nsSize = parseInt(hdr.subarray(94, 102).toString("ascii"), 16)
    const nameStart = i + 110
    const nameEnd = nameStart + nsSize
    const name = raw.subarray(nameStart, nameEnd).toString("utf8").replace(/\0+$/, "")
    const dataStart = (nameEnd + 3) & ~3
    const dataEnd = dataStart + fsSize
    let data = raw.subarray(dataStart, dataEnd)
    const nextI = (dataEnd + 3) & ~3

    if (name === "init" || name === "./init") {
      data = Buffer.from(INIT_SCRIPT, "utf8")
      hdr.write(data.length.toString(16).padStart(8, "0"), 54, "ascii")
      patchedInit = true
    } else if (cjshBin && (name === "bin/cjsh" || name === "./bin/cjsh")) {
      data = cjshBin
      hdr.write(data.length.toString(16).padStart(8, "0"), 54, "ascii")
      patchedCjsh = true
    }

    chunks.push(hdr, raw.subarray(nameStart, nameEnd))
    const pad1 = (4 - ((110 + nsSize) % 4)) % 4
    if (pad1) chunks.push(Buffer.alloc(pad1))
    chunks.push(data)
    const pad2 = (4 - (data.length % 4)) % 4
    if (pad2) chunks.push(Buffer.alloc(pad2))
    i = nextI
    if (name === "TRAILER!!!") break
  }

  if (!patchedInit || !patchedCjsh) {
    throw new Error(`Failed patching initrd (init=${patchedInit}, cjsh=${patchedCjsh})`)
  }
  return Buffer.concat(chunks)
}

const initrdBuf = buildUncompressedInitrd()
const wasmMod = await WebAssembly.compile(fs.readFileSync(path.join(srcRuntime, "v86.wasm")))
const bios = { buffer: fs.readFileSync(path.join(srcRuntime, "seabios.bin")).buffer }
const bzimage = { buffer: fs.readFileSync(path.join(srcRuntime, "bzImage")).buffer }

const vm = new V86({
  wasm_fn: async imports => (await WebAssembly.instantiate(wasmMod, imports)).exports,
  bios,
  bzimage,
  initrd: { buffer: initrdBuf.buffer.slice(initrdBuf.byteOffset, initrdBuf.byteOffset + initrdBuf.byteLength) },
  memory_size: MEMORY_BYTES,
  cmdline: "quiet tsc=reliable",
  autostart: true,
  disable_keyboard: true,
  disable_mouse: true,
  disable_speaker: true,
  virtio_console: { type: "none" },
})

const stateBuf = await new Promise((resolve, reject) => {
  const timer = setTimeout(() => reject(new Error("Timed out booting Linux for snapshot capture")), 30_000)
  vm.add_listener("serial0-output-byte", byte => {
    if (byte === 82) {
      // Wait briefly so dd enters blocking read on /dev/hvc0 before freezing VM state.
      setTimeout(async () => {
        try {
          await vm.stop()
          const st = await vm.save_state()
          clearTimeout(timer)
          resolve(st)
        } catch (error) {
          clearTimeout(timer)
          reject(error)
        }
      }, 150)
    }
  })
})

const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "cjsh-snap-"))
const rawPath = path.join(tmpDir, "state.bin")
const zstPath = path.join(tmpDir, "state.bin.zst")
try {
  fs.writeFileSync(rawPath, Buffer.from(stateBuf))
  execFileSync("zstd", ["-19", "--long=26", "-f", rawPath, "-o", zstPath])
  const zstPayload = fs.readFileSync(zstPath)

  // Verify v86's built-in zstd decoder reproduces the exact snapshot bytes.
  const verified = vm.zstd_decompress(stateBuf.byteLength, new Uint8Array(zstPayload))
  if (Buffer.compare(Buffer.from(verified), Buffer.from(stateBuf)) !== 0) {
    throw new Error("v86 zstd_decompress verification mismatch")
  }

  fs.mkdirSync(outRuntime, { recursive: true })
  const header = Buffer.alloc(8)
  header.writeUInt32LE(stateBuf.byteLength, 0)
  header.writeUInt32LE(MEMORY_BYTES, 4)
  const outPath = path.join(outRuntime, "state.v86zst")
  fs.writeFileSync(outPath, Buffer.concat([header, zstPayload]))
  console.log(
    `Wrote ${outPath}: ${(zstPayload.length / 1024 / 1024).toFixed(2)} MB compressed (from ${(stateBuf.byteLength / 1024 / 1024).toFixed(2)} MB raw)`
  )
} finally {
  await vm.destroy()
  fs.rmSync(tmpDir, { recursive: true, force: true })
}
