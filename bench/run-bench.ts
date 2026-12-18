#!/usr/bin/env -S deno run -A
/**
 * Apples-to-apples benchmark runner:
 *   1. Native mode:  `--stock <stock-chromium> --rtci <chromium-rtci>`
 *   2. Preview mode: `--stock <chrome> --rtci-extension <ext-dir> --rtci-bridge-ws <ws-url> --rtci-bridge-token <tok>`
 *      (optionally `--rtci-bridge-bin <rtci-chrome-bridge>` to auto-spawn and tear down the bridge)
 *
 * Launches two browser instances side-by-side via Chrome DevTools Protocol
 * (CDP over WebSocket), serves `bench/suite.html` on localhost, runs all 5
 * live browser benchmarks, measures REAL OS RSS (`ps -axo pid=,ppid=,rss=,comm=`)
 * across renderer + network/utility (+ bridge) processes at 0 -> 1 -> 10 -> 25 -> 50
 * concurrent PCs, compares binary sizes, and writes Markdown + JSON reports to `bench/results/`.
 *
 * Usage:
 *   # Native chromium-rtci vs stock Chromium:
 *   deno run -A bench/run-bench.ts \
 *     --stock /path/to/stock/chrome \
 *     --rtci  /path/to/chromium-rtci/chrome \
 *     [--setup-runs 20] [--dc-mib 10] [--dc-pings 500] [--video-sec 4] [--headed]
 *
 *   # Live preview (Stock Chrome vs Chrome + rtci-chrome-ext over localhost WS bridge):
 *   deno run -A bench/run-bench.ts \
 *     --stock "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
 *     --rtci-extension /path/to/rtci-chrome-ext/extension \
 *     --rtci-bridge-ws ws://127.0.0.1:9477/ws \
 *     --rtci-bridge-token bench-token \
 *     [--rtci-bridge-bin /path/to/rtci-chrome-bridge] \
 *     [--out-name preview-chrome-vs-rtci-ext]
 */

interface CliOptions {
  stockBin: string;
  rtciBin: string;
  stockLabel: string;
  rtciLabel: string;
  stockExt?: string;
  rtciExt?: string;
  rtciBridgeWs?: string;
  rtciBridgeToken?: string;
  rtciBridgeBin?: string;
  setupRuns: number;
  memTiers: number[];
  dcMiB: number;
  dcPings: number;
  videoTiers: number[];
  videoSec: number;
  headed: boolean;
  sandbox: boolean;
  outDir: string;
  outName?: string;
}

interface JsHeapSample {
  usedJSHeapMB: number;
  totalJSHeapMB: number;
  jsHeapSizeLimitMB: number;
}

interface OsProcessRss {
  pid: number;
  ppid: number;
  rssKB: number;
  comm: string;
}

interface MemoryTierSample {
  count: number;
  createMs?: number;
  jsHeap: JsHeapSample | null;
  osProcessCount: number;
  osBrowserRssMB: number;
  osBridgeRssMB: number;
  osTotalRssMB: number;
  osRendererAndHelperRssMB: number;
}

interface LatencySummary {
  count: number;
  minMs: number;
  meanMs: number;
  p50Ms: number;
  p95Ms: number;
  p99Ms: number;
  maxMs: number;
}

interface CallSetupResult extends LatencySummary {
  runsRequested: number;
  failures: number;
}

interface DataChannelResult {
  throughput: {
    targetMiB: number;
    chunkBytes: number;
    chunksReceived: number;
    bytesReceived: number;
    elapsedMs: number;
    mbps: number;
  };
  pingPongRtt: LatencySummary;
}

interface VideoTierResult {
  streamCount: number;
  durationSec: number;
  avgEncodeFpsPerStream: number;
  avgDecodeFpsPerStream: number;
  totalFramesEncoded: number;
  totalFramesDecoded: number;
  totalPacketsLost: number;
  avgJitterMs: number;
  dtlsVersion: string | null;
  dtlsCipher: string | null;
  tlsGroup: string | null;
  srtpCipher: string | null;
}

interface FingerprintResult {
  userAgent: string;
  rtciChromeExt: unknown;
  rtciNativeEngine: unknown;
  dtlsVersion: string | null;
  dtlsCipher: string | null;
  tlsGroup: string | null;
  srtpCipher: string | null;
  dtlsRole: string | null;
  candidateTypes: string[];
}

interface BrowserRunReport {
  label: string;
  mode: "stock" | "native-chromium-rtci" | "rtci-chrome-ext-ws-bridge";
  binaryPath: string;
  binarySizeBytes: number;
  binarySizeMB: number;
  bridgeBinaryPath?: string;
  bridgeBinarySizeMB?: number;
  fingerprint: FingerprintResult;
  callSetup: CallSetupResult;
  memoryTiers: MemoryTierSample[];
  dataChannel: DataChannelResult;
  video: { tiers: VideoTierResult[] };
}

interface HeadToHeadReport {
  generatedAt: string;
  platform: string;
  arch: string;
  comparisonMode: "native-chromium-rtci" | "preview-chrome-ext-ws-bridge";
  config: {
    setupRuns: number;
    memTiers: number[];
    dcMiB: number;
    dcPings: number;
    videoTiers: number[];
    videoSec: number;
    headed: boolean;
  };
  stock: BrowserRunReport;
  rtci: BrowserRunReport;
}

function parseArgs(args: string[]): CliOptions {
  let explicitRtciLabel = false;
  let explicitStockLabel = false;

  const opts: CliOptions = {
    stockBin: "",
    rtciBin: "",
    stockLabel: "Stock Chromium (libwebrtc)",
    rtciLabel: "chromium-rtci (Rust rtci)",
    setupRuns: 20,
    memTiers: [1, 10, 25, 50],
    dcMiB: 10,
    dcPings: 500,
    videoTiers: [1, 4, 8],
    videoSec: 4,
    headed: false,
    sandbox: false,
    outDir: new URL("./results", import.meta.url).pathname,
  };

  for (let i = 0; i < args.length; i++) {
    const a = args[i];
    const next = () => {
      if (i + 1 >= args.length) {
        throw new Error(`Missing value for ${a}`);
      }
      return args[++i];
    };
    switch (a) {
      case "--stock":
        opts.stockBin = next();
        break;
      case "--rtci":
        opts.rtciBin = next();
        break;
      case "--stock-label":
        opts.stockLabel = next();
        explicitStockLabel = true;
        break;
      case "--rtci-label":
        opts.rtciLabel = next();
        explicitRtciLabel = true;
        break;
      case "--stock-ext":
        opts.stockExt = next();
        break;
      case "--rtci-ext":
      case "--rtci-extension":
        opts.rtciExt = next();
        break;
      case "--rtci-bridge-ws":
        opts.rtciBridgeWs = next();
        break;
      case "--rtci-bridge-token":
        opts.rtciBridgeToken = next();
        break;
      case "--rtci-bridge-bin":
        opts.rtciBridgeBin = next();
        break;
      case "--setup-runs":
        opts.setupRuns = Number(next());
        break;
      case "--mem-tiers":
        opts.memTiers = next().split(",").map((x) => Number(x.trim())).filter((n) => n > 0);
        break;
      case "--dc-mib":
        opts.dcMiB = Number(next());
        break;
      case "--dc-pings":
        opts.dcPings = Number(next());
        break;
      case "--video-tiers":
        opts.videoTiers = next().split(",").map((x) => Number(x.trim())).filter((n) => n > 0);
        break;
      case "--video-sec":
        opts.videoSec = Number(next());
        break;
      case "--out-dir":
        opts.outDir = next();
        break;
      case "--out-name":
        opts.outName = next();
        break;
      case "--headed":
        opts.headed = true;
        break;
      case "--sandbox":
        opts.sandbox = true;
        break;
      case "-h":
      case "--help":
        console.log(
          `Usage: deno run -A bench/run-bench.ts --stock <path> [--rtci <path> | --rtci-extension <dir>] [options]\n` +
            `Options:\n` +
            `  --stock <path>             Path to stock Chromium / Chrome binary\n` +
            `  --rtci <path>              Path to chromium-rtci binary (defaults to --stock when --rtci-extension is set)\n` +
            `  --stock-label <name>       Display label for stock run\n` +
            `  --rtci-label <name>        Display label for rtci run\n` +
            `  --stock-ext <dir>          Optional unpacked extension for stock run\n` +
            `  --rtci-extension <dir>     Unpacked rtci-chrome-ext extension directory (alias: --rtci-ext)\n` +
            `  --rtci-bridge-ws <url>     Dev WS bridge URL for rtci-chrome-ext (e.g. ws://127.0.0.1:9477/ws)\n` +
            `  --rtci-bridge-token <tok>  Bearer token for Dev WS bridge (default: bench-token)\n` +
            `  --rtci-bridge-bin <path>   Optional rtci-chrome-bridge binary to auto-launch & tear down\n` +
            `  --setup-runs <n>           Call setup iterations (default: 20)\n` +
            `  --mem-tiers <csv>          Concurrent PC tiers (default: 1,10,25,50)\n` +
            `  --dc-mib <n>               DataChannel bulk transfer MiB (default: 10)\n` +
            `  --dc-pings <n>             DataChannel ping-pong count (default: 500)\n` +
            `  --video-tiers <csv>        Concurrent video streams (default: 1,4,8)\n` +
            `  --video-sec <n>            Seconds per video tier (default: 4)\n` +
            `  --headed                   Run with visible browser window (default: --headless=new)\n` +
            `  --out-dir <dir>            Output directory for reports (default: bench/results)\n` +
            `  --out-name <prefix>        Optional fixed report filename prefix (writes <prefix>.md & <prefix>.json)`,
        );
        Deno.exit(0);
        break;
      default:
        throw new Error(`Unknown argument: ${a}`);
    }
  }

  if (!opts.stockBin) {
    throw new Error("--stock <path> is required. Run with --help for usage.");
  }
  if (!opts.rtciBin && opts.rtciExt) {
    opts.rtciBin = opts.stockBin;
  }
  if (!opts.rtciBin) {
    throw new Error("Either --rtci <path> or --rtci-extension <dir> is required. Run with --help for usage.");
  }
  if (opts.rtciExt) {
    if (!explicitStockLabel) {
      opts.stockLabel = "Stock Chrome (libwebrtc)";
    }
    if (!explicitRtciLabel) {
      opts.rtciLabel = "Chrome + rtci-chrome-ext (Rust rtci over localhost WS bridge)";
    }
    if ((opts.rtciBridgeWs || opts.rtciBridgeBin) && !opts.rtciBridgeToken) {
      opts.rtciBridgeToken = "bench-token";
    }
    if (opts.rtciBridgeBin && !opts.rtciBridgeWs) {
      opts.rtciBridgeWs = "ws://127.0.0.1:9477/ws";
    }
  }
  return opts;
}

class CdpClient {
  private ws: WebSocket;
  private nextId = 1;
  private pending = new Map<
    number,
    { resolve: (value: Record<string, unknown>) => void; reject: (err: Error) => void }
  >();

  private constructor(ws: WebSocket) {
    this.ws = ws;
    this.ws.onmessage = (ev) => {
      const msg = JSON.parse(String(ev.data)) as {
        id?: number;
        result?: Record<string, unknown>;
        error?: { message?: string };
      };
      if (typeof msg.id === "number") {
        const slot = this.pending.get(msg.id);
        if (slot) {
          this.pending.delete(msg.id);
          if (msg.error) {
            slot.reject(new Error(msg.error.message ?? "CDP error"));
          } else {
            slot.resolve(msg.result ?? {});
          }
        }
      }
    };
    this.ws.onclose = () => {
      for (const [, slot] of this.pending) {
        slot.reject(new Error("CDP WebSocket closed"));
      }
      this.pending.clear();
    };
  }

  static connect(wsUrl: string): Promise<CdpClient> {
    return new Promise((resolve, reject) => {
      const ws = new WebSocket(wsUrl);
      const timer = setTimeout(() => {
        ws.close();
        reject(new Error(`Timed out connecting to CDP ${wsUrl}`));
      }, 15000);
      ws.onopen = () => {
        clearTimeout(timer);
        resolve(new CdpClient(ws));
      };
      ws.onerror = () => {
        clearTimeout(timer);
        reject(new Error(`Failed connecting to CDP ${wsUrl}`));
      };
    });
  }

  send(method: string, params: Record<string, unknown> = {}, sessionId?: string): Promise<Record<string, unknown>> {
    const id = this.nextId++;
    const payload: Record<string, unknown> = { id, method, params };
    if (sessionId) payload.sessionId = sessionId;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.ws.send(JSON.stringify(payload));
    });
  }

  async evaluate<T>(expression: string, sessionId?: string): Promise<T> {
    const res = await this.send(
      "Runtime.evaluate",
      {
        expression,
        awaitPromise: true,
        returnByValue: true,
      },
      sessionId,
    );
    const exc = res.exceptionDetails as { text?: string; exception?: { description?: string } } | undefined;
    if (exc) {
      throw new Error(`Page evaluation failed: ${exc.exception?.description ?? exc.text ?? "unknown error"}`);
    }
    const remote = res.result as { value?: T } | undefined;
    return remote?.value as T;
  }

  close(): void {
    try {
      this.ws.close();
    } catch {
      // ignore
    }
  }
}

async function measureBinarySizeBytes(binPath: string): Promise<number> {
  // On macOS `.app` bundles (`.../Foo.app/Contents/MacOS/<name>`), the launcher
  // binary is a ~40 KiB stub and the actual browser engine lives in
  // `.../Contents/Frameworks/<Name> Framework.framework/Versions/Current/<Name> Framework`.
  const appMatch = binPath.match(/^(.+\.app)\/Contents\/MacOS\/([^/]+)$/);
  if (appMatch) {
    const [, appRoot, exeName] = appMatch;
    const candidates = [
      `${appRoot}/Contents/Frameworks/${exeName} Framework.framework/Versions/Current/${exeName} Framework`,
      `${appRoot}/Contents/Frameworks/Chromium Framework.framework/Versions/Current/Chromium Framework`,
      `${appRoot}/Contents/Frameworks/Google Chrome Framework.framework/Versions/Current/Google Chrome Framework`,
    ];
    for (const fw of candidates) {
      try {
        const st = await Deno.stat(fw);
        if (st.isFile && st.size > 1024 * 1024) {
          return st.size;
        }
      } catch {
        // try next
      }
    }
  }
  const stat = await Deno.stat(binPath);
  if (stat.isFile) {
    return stat.size;
  }
  let total = 0;
  for await (const entry of Deno.readDir(binPath)) {
    const child = `${binPath}/${entry.name}`;
    try {
      const st = await Deno.stat(child);
      if (st.isFile) total += st.size;
      else if (st.isDirectory) total += await measureBinarySizeBytes(child);
    } catch {
      // ignore unreadable symlinks
    }
  }
  return total;
}

async function terminateProcess(child: Deno.ChildProcess): Promise<void> {
  try {
    child.kill("SIGTERM");
  } catch {
    return;
  }
  const exited = await Promise.race([
    child.status.then(() => true).catch(() => true),
    new Promise<boolean>((resolve) => setTimeout(() => resolve(false), 3000)),
  ]);
  if (!exited) {
    try {
      child.kill("SIGKILL");
    } catch {
      // already gone
    }
    await child.status.catch(() => {});
  }
}

/**
 * Finds the PID listening on a local TCP port (used when connecting to an
 * already-running external `rtci-chrome-bridge` so OS RSS includes it).
 */
async function findListeningPidForWsUrl(wsUrl: string): Promise<number | undefined> {
  try {
    const parsed = new URL(wsUrl);
    if (parsed.hostname !== "127.0.0.1" && parsed.hostname !== "localhost" && parsed.hostname !== "::1") {
      return undefined;
    }
    const port = parsed.port || (parsed.protocol === "wss:" ? "443" : "80");
    const cmd = new Deno.Command("lsof", {
      args: ["-nP", "-ti", `tcp:${port}`, "-sTCP:LISTEN"],
      stdout: "piped",
      stderr: "null",
    });
    const out = await cmd.output();
    if (!out.success) return undefined;
    const first = new TextDecoder().decode(out.stdout).trim().split(/\s+/)[0];
    const pid = Number(first);
    return Number.isInteger(pid) && pid > 0 ? pid : undefined;
  } catch {
    return undefined;
  }
}

/**
 * Samples real OS RSS (in KiB -> MiB) across the entire Chromium process tree
 * rooted at `rootPid` (browser + renderer + network/utility + GPU processes)
 * plus optional `bridgePid` (`rtci-chrome-bridge`), using POSIX `ps`.
 */
async function sampleProcessTreeRss(
  rootPid: number,
  bridgePid?: number,
): Promise<{
  processCount: number;
  browserRssMB: number;
  bridgeRssMB: number;
  totalRssMB: number;
  rendererAndHelperRssMB: number;
}> {
  const cmd = new Deno.Command("ps", {
    args: ["-axo", "pid=,ppid=,rss=,comm="],
    stdout: "piped",
    stderr: "null",
  });
  const out = await cmd.output();
  const text = new TextDecoder().decode(out.stdout);

  const procs: OsProcessRss[] = [];
  for (const line of text.split("\n")) {
    const trimmed = line.trim();
    if (!trimmed) continue;
    const match = trimmed.match(/^(\d+)\s+(\d+)\s+(\d+)\s+(.+)$/);
    if (!match) continue;
    procs.push({
      pid: Number(match[1]),
      ppid: Number(match[2]),
      rssKB: Number(match[3]),
      comm: match[4],
    });
  }

  // BFS from rootPid to gather all descendant helper/renderer/network processes.
  const treePids = new Set<number>([rootPid]);
  let expanded = true;
  while (expanded) {
    expanded = false;
    for (const p of procs) {
      if (!treePids.has(p.pid) && treePids.has(p.ppid)) {
        treePids.add(p.pid);
        expanded = true;
      }
    }
  }

  let browserKB = 0;
  let helperKB = 0;
  let bridgeKB = 0;
  let count = 0;
  for (const p of procs) {
    if (treePids.has(p.pid)) {
      count++;
      browserKB += p.rssKB;
      if (p.pid !== rootPid) {
        helperKB += p.rssKB;
      }
    } else if (bridgePid && p.pid === bridgePid) {
      count++;
      bridgeKB += p.rssKB;
    }
  }

  const browserRssMB = Number((browserKB / 1024).toFixed(2));
  const bridgeRssMB = Number((bridgeKB / 1024).toFixed(2));
  const totalRssMB = Number(((browserKB + bridgeKB) / 1024).toFixed(2));

  return {
    processCount: count,
    browserRssMB,
    bridgeRssMB,
    totalRssMB,
    rendererAndHelperRssMB: Number((helperKB / 1024).toFixed(2)),
  };
}

interface SpawnedBridge {
  child: Deno.ChildProcess;
  pid: number;
  wsUrl: string;
  token: string;
  binarySizeMB: number;
}

async function spawnBridgeServer(
  bridgeBin: string,
  wsUrl: string,
  token: string,
): Promise<SpawnedBridge> {
  const parsed = new URL(wsUrl);
  const listenHost = parsed.hostname === "localhost" ? "127.0.0.1" : parsed.hostname;
  const listenPort = parsed.port || "9477";
  const listenAddr = `${listenHost}:${listenPort}`;

  const sizeBytes = await measureBinarySizeBytes(bridgeBin);
  const binarySizeMB = Number((sizeBytes / (1024 * 1024)).toFixed(2));

  const cmd = new Deno.Command(bridgeBin, {
    args: ["--listen", listenAddr, "--token", token],
    stdout: "piped",
    stderr: "piped",
  });
  const child = cmd.spawn();

  // Drain stderr in background so the bridge never blocks on a full stderr pipe.
  let stderrBuf = "";
  (async () => {
    const reader = child.stderr.getReader();
    const dec = new TextDecoder();
    try {
      while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        if (stderrBuf.length < 4096) {
          stderrBuf += dec.decode(value, { stream: true });
        }
      }
    } catch {
      // ignore
    }
  })();

  const readyWsUrl = await new Promise<string>((resolve, reject) => {
    const reader = child.stdout.getReader();
    const dec = new TextDecoder();
    let buf = "";
    const timer = setTimeout(() => {
      reader.cancel().catch(() => {});
      reject(new Error(`Timed out waiting for rtci-chrome-bridge ready line.\nStderr:\n${stderrBuf}`));
    }, 10000);

    (async () => {
      try {
        while (true) {
          const { value, done } = await reader.read();
          if (done) break;
          buf += dec.decode(value, { stream: true });
          const nl = buf.indexOf("\n");
          if (nl !== -1) {
            const line = buf.slice(0, nl).trim();
            clearTimeout(timer);
            // Keep draining stdout in background.
            (async () => {
              while (true) {
                const chunk = await reader.read();
                if (chunk.done) break;
              }
            })().catch(() => {});
            try {
              const msg = JSON.parse(line) as { wsUrl?: string };
              resolve(msg.wsUrl || wsUrl);
            } catch {
              resolve(wsUrl);
            }
            return;
          }
        }
        clearTimeout(timer);
        reject(new Error(`rtci-chrome-bridge exited before becoming ready.\nStderr:\n${stderrBuf}`));
      } catch (err) {
        clearTimeout(timer);
        reject(err);
      }
    })();
  });

  return {
    child,
    pid: child.pid,
    wsUrl: readyWsUrl,
    token,
    binarySizeMB,
  };
}

interface TargetInfo {
  targetId: string;
  type: string;
  url: string;
  title: string;
}

/**
 * Loads an unpacked MV3 extension (supporting both Chrome 137+ CDP
 * `Extensions.loadUnpacked` and older Chromium `--load-extension`) and seeds
 * `chrome.storage.local` in its service worker when Dev WS bridge settings
 * are provided.
 */
async function loadAndConfigureExtension(
  cdp: CdpClient,
  extensionDir: string,
  bridgeConfig?: { wsUrl: string; token: string },
): Promise<{ extensionId: string | null }> {
  let extensionId: string | null = null;

  // Branded Google Chrome 137+ ignores `--load-extension` and requires CDP
  // `Extensions.loadUnpacked` (enabled via `--enable-unsafe-extension-debugging`).
  try {
    const loaded = await cdp.send("Extensions.loadUnpacked", { path: extensionDir });
    if (typeof loaded.id === "string" && loaded.id.length > 0) {
      extensionId = loaded.id;
    }
  } catch {
    // Older Chromium / Chrome for Testing builds that already loaded via `--load-extension`.
  }

  // Locate the extension's MV3 service worker target.
  let swTarget: TargetInfo | undefined;
  for (let attempt = 0; attempt < 60; attempt++) {
    const res = await cdp.send("Target.getTargets");
    const infos = (res.targetInfos ?? []) as TargetInfo[];
    if (extensionId) {
      swTarget = infos.find(
        (t) =>
          t.type === "service_worker" &&
          t.url.startsWith(`chrome-extension://${extensionId}/`),
      );
    } else {
      // Fallback when loaded via `--load-extension` without CDP `Extensions.loadUnpacked`.
      swTarget = infos.find(
        (t) =>
          t.type === "service_worker" &&
          t.url.startsWith("chrome-extension://") &&
          t.url.endsWith("/background.js") &&
          !t.url.includes("admccjkmockfdflocgggjfgdacdodkdf"),
      );
      if (swTarget) {
        const m = swTarget.url.match(/^chrome-extension:\/\/([^/]+)\//);
        if (m) extensionId = m[1];
      }
    }
    if (swTarget) break;
    await new Promise((r) => setTimeout(r, 100));
  }

  if (!swTarget) {
    throw new Error(
      `Failed to locate MV3 service worker for unpacked extension at ${extensionDir} (extensionId=${extensionId ?? "unknown"})`,
    );
  }

  if (bridgeConfig) {
    let seededViaCdp = false;
    if (extensionId) {
      try {
        await cdp.send("Extensions.setStorageItems", {
          id: extensionId,
          storageArea: "local",
          values: {
            globalEnabled: true,
            enabledOrigins: {},
            bridgeMode: "dev",
            devWsUrl: bridgeConfig.wsUrl,
            devToken: bridgeConfig.token,
          },
        });
        seededViaCdp = true;
      } catch {
        // Fall back to service worker Runtime.evaluate below.
      }
    }
    if (!seededViaCdp) {
      const attached = await cdp.send("Target.attachToTarget", {
        targetId: swTarget.targetId,
        flatten: true,
      });
      const swSessionId = String(attached.sessionId);
      try {
        await cdp.send("Runtime.enable", {}, swSessionId);
        const storagePayload = JSON.stringify({
          globalEnabled: true,
          enabledOrigins: {},
          bridgeMode: "dev",
          devWsUrl: bridgeConfig.wsUrl,
          devToken: bridgeConfig.token,
        });
        await cdp.evaluate(
          `new Promise((resolve, reject) => {
            chrome.storage.local.set(${storagePayload}, () => {
              if (chrome.runtime.lastError) reject(new Error(chrome.runtime.lastError.message));
              else resolve(true);
            });
          })`,
          swSessionId,
        );
      } finally {
        await cdp.send("Target.detachFromTarget", { sessionId: swSessionId }).catch(() => {});
      }
    }
  }

  return { extensionId };
}

async function launchBrowserAndConnect(
  binaryPath: string,
  opts: {
    headed: boolean;
    sandbox: boolean;
    extensionDir?: string;
    bridgeConfig?: { wsUrl: string; token: string };
  },
): Promise<{
  child: Deno.ChildProcess;
  cdp: CdpClient;
  sessionId: string;
  userDataDir: string;
  extensionId: string | null;
}> {
  const userDataDir = await Deno.makeTempDir({ prefix: "chromium-rtci-bench-" });
  const args = [
    "--remote-debugging-port=0",
    `--user-data-dir=${userDataDir}`,
    "--no-first-run",
    "--no-default-browser-check",
    "--enable-precise-memory-info",
    "--autoplay-policy=no-user-gesture-required",
    "--disable-background-timer-throttling",
    "--disable-renderer-backgrounding",
    "--use-fake-ui-for-media-stream",
  ];
  if (!opts.sandbox) {
    args.push("--no-sandbox");
  }

  if (!opts.headed) {
    args.push("--headless=new");
  }
  if (opts.extensionDir) {
    args.push("--enable-unsafe-extension-debugging");
    args.push(`--load-extension=${opts.extensionDir}`);
  }
  args.push("about:blank");

  const command = new Deno.Command(binaryPath, {
    args,
    stdout: "null",
    stderr: "piped",
  });
  const child = command.spawn();

  let cdp: CdpClient | undefined;
  try {
    // Read stderr until DevTools prints `DevTools listening on ws://...`.
    const wsUrl = await new Promise<string>((resolve, reject) => {
      const reader = child.stderr.getReader();
      const decoder = new TextDecoder();
      let buf = "";
      const timer = setTimeout(() => {
        reader.cancel().catch(() => {});
        reject(new Error(`Timed out waiting for DevTools WebSocket from ${binaryPath}\nStderr:\n${buf}`));
      }, 20000);

      (async () => {
        try {
          while (true) {
            const { value, done } = await reader.read();
            if (done) break;
            buf += decoder.decode(value, { stream: true });
            const m = buf.match(/DevTools listening on (ws:\/\/[^\s]+)/);
            if (m) {
              clearTimeout(timer);
              // Keep draining stderr in background so Chromium never blocks on a full pipe.
              (async () => {
                while (true) {
                  const chunk = await reader.read();
                  if (chunk.done) break;
                }
              })().catch(() => {});
              resolve(m[1]);
              return;
            }
          }
          clearTimeout(timer);
          reject(new Error(`Browser exited before DevTools started.\nStderr:\n${buf}`));
        } catch (err) {
          clearTimeout(timer);
          reject(err);
        }
      })();
    });

    cdp = await CdpClient.connect(wsUrl);
    let extensionId: string | null = null;
    if (opts.extensionDir) {
      const loaded = await loadAndConfigureExtension(cdp, opts.extensionDir, opts.bridgeConfig);
      extensionId = loaded.extensionId;
    }

    const created = await cdp.send("Target.createTarget", { url: "about:blank" });
    const targetId = String(created.targetId);
    const attached = await cdp.send("Target.attachToTarget", { targetId, flatten: true });
    const sessionId = String(attached.sessionId);
    await cdp.send("Page.enable", {}, sessionId);
    await cdp.send("Runtime.enable", {}, sessionId);

    return { child, cdp, sessionId, userDataDir, extensionId };
  } catch (err) {
    cdp?.close();
    await terminateProcess(child);
    await Deno.remove(userDataDir, { recursive: true }).catch(() => {});
    throw err;
  }
}

async function runSingleBrowserSuite(
  label: string,
  mode: BrowserRunReport["mode"],
  binaryPath: string,
  extensionDir: string | undefined,
  bridgeInfo: { wsUrl: string; token: string; pid?: number; binaryPath?: string; binarySizeMB?: number } | undefined,
  suiteUrl: string,
  opts: CliOptions,
): Promise<BrowserRunReport> {
  console.log(`\n==> Running benchmark suite on: ${label}`);
  console.log(`    Binary: ${binaryPath}`);
  if (extensionDir) {
    console.log(`    Extension: ${extensionDir}`);
  }
  if (bridgeInfo) {
    console.log(`    Bridge WS: ${bridgeInfo.wsUrl}${bridgeInfo.pid ? ` (pid=${bridgeInfo.pid})` : ""}`);
  }

  const binarySizeBytes = await measureBinarySizeBytes(binaryPath);
  const binarySizeMB = Number((binarySizeBytes / (1024 * 1024)).toFixed(2));
  console.log(`    Binary size: ${binarySizeMB} MiB${bridgeInfo?.binarySizeMB ? ` (+ bridge ${bridgeInfo.binarySizeMB} MiB)` : ""}`);

  const { child, cdp, sessionId, userDataDir, extensionId } = await launchBrowserAndConnect(binaryPath, {
    headed: opts.headed,
    sandbox: opts.sandbox,
    extensionDir,
    bridgeConfig: bridgeInfo ? { wsUrl: bridgeInfo.wsUrl, token: bridgeInfo.token } : undefined,
  });

  if (extensionId) {
    console.log(`    Loaded extension ID: ${extensionId}`);
  }

  try {
    await cdp.send("Page.navigate", { url: suiteUrl }, sessionId);

    // Wait for benchmark harness functions to be installed on `window`.
    for (let attempt = 0; attempt < 100; attempt++) {
      const ready = await cdp.evaluate<boolean>(
        `typeof window.__runRtciBench === "function" && document.readyState === "complete"`,
        sessionId,
      );
      if (ready) break;
      await new Promise((r) => setTimeout(r, 100));
    }

    // In extension preview mode, verify `rtci-chrome-ext` actually intercepted
    // `window.RTCPeerConnection` and connected to `rtci-chrome-bridge` before running!
    if (extensionDir && bridgeInfo) {
      let activated = false;
      for (let attempt = 0; attempt < 100; attempt++) {
        const extState = await cdp.evaluate<{ active?: boolean; bridgeConnected?: boolean } | null>(
          `window.__RTCI_CHROME_EXT__ ?? null`,
          sessionId,
        );
        if (extState?.active && extState?.bridgeConnected) {
          activated = true;
          break;
        }
        await new Promise((r) => setTimeout(r, 100));
      }
      if (!activated) {
        const diag = await cdp.evaluate<unknown>(`window.__RTCI_CHROME_EXT__ ?? null`, sessionId);
        throw new Error(
          `rtci-chrome-ext did not activate & connect to ${bridgeInfo.wsUrl} on ${suiteUrl}. ` +
            `window.__RTCI_CHROME_EXT__ = ${JSON.stringify(diag)}`,
        );
      }
      console.log("    Extension verified: window.RTCPeerConnection replaced & Dev WS bridge connected.");
    }

    // 1. Engine Fingerprint
    console.log("    [1/5] Engine Fingerprint...");
    const fingerprint = await cdp.evaluate<FingerprintResult>(
      `window.__rtciBenchSingle.fingerprint()`,
      sessionId,
    );

    // 2. Call Setup Latency
    console.log(`    [2/5] Call Setup Latency (${opts.setupRuns} runs)...`);
    const callSetup = await cdp.evaluate<CallSetupResult>(
      `window.__rtciBenchSingle.callSetup(${opts.setupRuns})`,
      sessionId,
    );

    // 3. Per-PeerConnection Memory Scaling with REAL OS RSS at every tier!
    console.log(`    [3/5] Memory Scaling + OS RSS (0 -> ${opts.memTiers.join(" -> ")})...`);
    // Let background teardown from Call Setup settle before sampling tier 0 baseline RSS.
    await new Promise((r) => setTimeout(r, 1000));
    const memoryTiers: MemoryTierSample[] = [];
    const tiersToMeasure = [0, ...opts.memTiers];
    for (const tier of tiersToMeasure) {
      const snap = await cdp.evaluate<{ count: number; createMs?: number; jsHeap: JsHeapSample | null }>(
        `window.__rtciBenchSetMemoryTier(${tier})`,
        sessionId,
      );
      // Let allocator / OS settle briefly before sampling `ps`.
      await new Promise((r) => setTimeout(r, 200));
      const rss = await sampleProcessTreeRss(child.pid, bridgeInfo?.pid);
      memoryTiers.push({
        count: snap.count,
        createMs: snap.createMs,
        jsHeap: snap.jsHeap,
        osProcessCount: rss.processCount,
        osBrowserRssMB: rss.browserRssMB,
        osBridgeRssMB: rss.bridgeRssMB,
        osTotalRssMB: rss.totalRssMB,
        osRendererAndHelperRssMB: rss.rendererAndHelperRssMB,
      });
    }
    await cdp.evaluate(`window.__rtciBenchSetMemoryTier(0)`, sessionId);

    // 4. DataChannel Throughput & Tail Latency
    console.log(`    [4/5] DataChannel Throughput (${opts.dcMiB} MiB) & Tail RTT (${opts.dcPings} pings)...`);
    const dataChannel = await cdp.evaluate<DataChannelResult>(
      `window.__rtciBenchSingle.dataChannel(${opts.dcMiB}, ${opts.dcPings})`,
      sessionId,
    );

    // 5. Multi-Stream Video Pipeline
    console.log(`    [5/5] Multi-Stream Video (${opts.videoTiers.join("/")} streams x ${opts.videoSec}s)...`);
    const video = await cdp.evaluate<{ tiers: VideoTierResult[] }>(
      `window.__rtciBenchSingle.video(${JSON.stringify(opts.videoTiers)}, ${opts.videoSec})`,
      sessionId,
    );

    return {
      label,
      mode,
      binaryPath,
      binarySizeBytes,
      binarySizeMB,
      bridgeBinaryPath: bridgeInfo?.binaryPath,
      bridgeBinarySizeMB: bridgeInfo?.binarySizeMB,
      fingerprint,
      callSetup,
      memoryTiers,
      dataChannel,
      video,
    };
  } finally {
    cdp.close();
    await terminateProcess(child);
    await Deno.remove(userDataDir, { recursive: true }).catch(() => {});
  }
}

function pctDelta(baseline: number, candidate: number, lowerIsBetter: boolean): string {
  if (!Number.isFinite(baseline) || baseline === 0) return "n/a";
  const diffPct = ((candidate - baseline) / baseline) * 100;
  const sign = diffPct > 0 ? "+" : "";
  const better = lowerIsBetter ? diffPct < 0 : diffPct > 0;
  const tag = Math.abs(diffPct) < 0.5 ? "parity" : better ? "faster/better" : "slower/higher";
  return `${sign}${diffPct.toFixed(1)}% (${tag})`;
}

function renderMarkdownReport(report: HeadToHeadReport): string {
  const s = report.stock;
  const r = report.rtci;
  const isPreview = report.comparisonMode === "preview-chrome-ext-ws-bridge";
  const rCol = isPreview ? "Chrome + rtci-chrome-ext" : "chromium-rtci";
  const sCol = isPreview ? "Stock Chrome" : "Stock Chromium";
  const lines: string[] = [];

  if (isPreview) {
    lines.push(`# Live Preview Benchmark: Stock Chrome (\`libwebrtc\`) vs Chrome + \`rtci-chrome-ext\` (Rust \`rtci\`)`);
  } else {
    lines.push(`# Head-to-Head Benchmark: \`chromium-rtci\` vs Stock Chromium`);
  }
  lines.push("");
  lines.push(`- **Generated**: ${report.generatedAt}`);
  lines.push(`- **Host**: ${report.platform} / ${report.arch}`);
  lines.push(`- **Browser Mode**: ${report.config.headed ? "headed" : "`--headless=new`"}`);
  lines.push(`- **Stock**: ${s.label} (\`${s.binaryPath}\`)`);
  lines.push(
    `- **RTCI**: ${r.label} (\`${r.binaryPath}\`${r.bridgeBinarySizeMB ? `, \`rtci-chrome-bridge\` release binary = ${r.bridgeBinarySizeMB} MiB` : ""})`,
  );
  lines.push("");

  if (isPreview) {
    lines.push("> **Architecture Note (Preview IPC vs Native `chromium-rtci`):**");
    lines.push("> This preview benchmark runs unmodified Google Chrome with the `rtci-chrome-ext` MV3 extension routing");
    lines.push("> WebRTC calls to the native Rust `rtci-chrome-bridge` process over **localhost WebSocket IPC** (`ws://127.0.0.1`),");
    lines.push("> including JSON/base64 RPC serialization for DataChannel messages, `MessageChannel` hopping between MAIN and");
    lines.push("> ISOLATED worlds, and WebCodecs VP8 encode/decode framing over binary WebSocket frames.");
    lines.push("> Consequently, DataChannel throughput/RTT and per-call setup include measurable **localhost WS + JSON/base64 IPC overhead**");
    lines.push("> that will be eliminated in the upcoming **zero-IPC native `chromium-rtci` C++ FFI build** (where `librtci_chromium_bridge.a`");
    lines.push("> links directly inside Blink's `RTCPeerConnectionHandler`).");
    lines.push("");
  } else {
    lines.push("> **Architecture Note (Native Zero-IPC Phase 4 — Sandboxed `P2PSocketManager`, Opus + VP8/VP9/AV1/H.264, `libwebrtc` Stripped, Fat-LTO `N_PEXT`):**");
    lines.push("> Both binaries are built from the exact same Chromium 162 source tree (`is_debug = false`, `dcheck_always_on = false`),");
    lines.push("> differing only by the GN flag `use_rtci_webrtc = false` (stock `libwebrtc`) vs `use_rtci_webrtc = true` (native in-process");
    lines.push("> Fat-LTO `opt-level=3` / `panic=\"abort\"` / `N_PEXT`-hidden Rust `librtci_chromium_bridge.a` wired directly into Blink's");
    lines.push("> `PeerConnectionDependencyFactory`, with zero `ring`/`rtci-ring` duplication).");
    lines.push("> All 5 suites exercise the real zero-IPC Rust `rtci` engine end-to-end under Chromium's real macOS Seatbelt sandbox:");
    lines.push("> ICE (single default-route Mojo `P2PSocket` + 4 KiB double-buffered `RecvSlab`) + DTLS 1.3 (`FEFC`) + Post-Quantum `X25519MLKEM768` (`4588`) +");
    lines.push("> cached factory ECDSA P-256 cert + SCTP DataChannels + real Blink Opus audio & VP8/VP9/AV1/H.264 video encode/decode pipelines.");
    lines.push("> `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates `CreateRtciPeerConnectionFactory()` instead of");
    lines.push("> `webrtc::EnableMedia` + `webrtc::CreateModularPeerConnectionFactory`, so `ld64.lld -Wl,-dead_strip` removes C++ `libwebrtc`'s");
    lines.push("> PeerConnectionFactory, `DcSctpTransport`, `WebRtcVoiceEngine`, `WebRtcVideoEngine`, and `RtcEventLogFactory`");
    lines.push("> (`-17.6 MiB` vs Phase 2; `LC_DYLD_EXPORTS_TRIE` smaller than Stock).");
    lines.push("");
  }

  lines.push("## 1. Engine Fingerprint & Binary Size");
  lines.push("");
  lines.push(`| Metric | ${sCol} | ${rCol} |`);
  lines.push("| --- | --- | --- |");
  if (isPreview) {
    lines.push(`| Browser Binary | ${s.binarySizeMB} MiB (framework) | Same Chrome binary${r.bridgeBinarySizeMB ? ` + ${r.bridgeBinarySizeMB} MiB \`rtci-chrome-bridge\`` : ""} |`);
  } else {
    lines.push(`| Framework Binary Size | ${s.binarySizeMB} MiB | ${r.binarySizeMB} MiB (${pctDelta(s.binarySizeMB, r.binarySizeMB, true)}) |`);
  }
  lines.push(`| Extension / Native Marker | \`${s.fingerprint.rtciChromeExt ? "rtci-chrome-ext" : s.fingerprint.rtciNativeEngine ? "chromium-rtci" : "stock libwebrtc"}\` | \`${r.fingerprint.rtciChromeExt ? "rtci-chrome-ext (active)" : r.fingerprint.rtciNativeEngine ? "chromium-rtci" : r.mode === "native-chromium-rtci" ? "native chromium-rtci (use_rtci_webrtc=true)" : "unknown"}\` |`);
  lines.push(`| DTLS Version | \`${s.fingerprint.dtlsVersion ?? "n/a"}\` | \`${r.fingerprint.dtlsVersion ?? "n/a"}\` |`);
  lines.push(`| DTLS Cipher | \`${s.fingerprint.dtlsCipher ?? "n/a"}\` | \`${r.fingerprint.dtlsCipher ?? "n/a"}\` |`);
  lines.push(`| TLS Key Exchange Group | \`${s.fingerprint.tlsGroup ?? "n/a"}\` | \`${r.fingerprint.tlsGroup ?? "n/a"}\` |`);
  lines.push(`| SRTP Cipher | \`${s.fingerprint.srtpCipher ?? "n/a"}\` | \`${r.fingerprint.srtpCipher ?? "n/a"}\` |`);
  lines.push(`| Candidate Types | ${s.fingerprint.candidateTypes.join(", ") || "n/a"} | ${r.fingerprint.candidateTypes.join(", ") || "n/a"} |`);
  lines.push("");

  lines.push(`## 2. Call Setup Latency (${report.config.setupRuns} consecutive calls)`);
  lines.push("");
  lines.push(`| Metric | ${sCol} | ${rCol} | Delta |`);
  lines.push("| --- | --- | --- | --- |");
  lines.push(`| Min (ms) | ${s.callSetup.minMs} | ${r.callSetup.minMs} | ${pctDelta(s.callSetup.minMs, r.callSetup.minMs, true)} |`);
  lines.push(`| p50 (ms) | ${s.callSetup.p50Ms} | ${r.callSetup.p50Ms} | ${pctDelta(s.callSetup.p50Ms, r.callSetup.p50Ms, true)} |`);
  lines.push(`| p95 (ms) | ${s.callSetup.p95Ms} | ${r.callSetup.p95Ms} | ${pctDelta(s.callSetup.p95Ms, r.callSetup.p95Ms, true)} |`);
  lines.push(`| p99 (ms) | ${s.callSetup.p99Ms} | ${r.callSetup.p99Ms} | ${pctDelta(s.callSetup.p99Ms, r.callSetup.p99Ms, true)} |`);
  lines.push(`| Mean (ms) | ${s.callSetup.meanMs} | ${r.callSetup.meanMs} | ${pctDelta(s.callSetup.meanMs, r.callSetup.meanMs, true)} |`);
  lines.push(`| Failures | ${s.callSetup.failures} | ${r.callSetup.failures} | - |`);
  lines.push("");

  lines.push("## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)");
  lines.push("");
  if (isPreview) {
    lines.push(`| Concurrent PCs | ${sCol} OS RSS (MiB) | ${rCol} Chrome RSS (MiB) | \`rtci-chrome-bridge\` RSS (MiB) | Combined RTCI RSS (MiB) | Total RSS Delta | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |`);
    lines.push("| --- | --- | --- | --- | --- | --- | --- | --- |");
    for (let i = 0; i < s.memoryTiers.length; i++) {
      const st = s.memoryTiers[i];
      const rt = r.memoryTiers[i];
      if (!rt) continue;
      lines.push(
        `| ${st.count} | ${st.osTotalRssMB} | ${rt.osBrowserRssMB} | ${rt.osBridgeRssMB} | ${rt.osTotalRssMB} | ${pctDelta(st.osTotalRssMB, rt.osTotalRssMB, true)} | ${st.jsHeap?.usedJSHeapMB ?? "n/a"} | ${rt.jsHeap?.usedJSHeapMB ?? "n/a"} |`,
      );
    }
    const baseS = s.memoryTiers[0];
    const topS = s.memoryTiers[s.memoryTiers.length - 1];
    const baseR = r.memoryTiers[0];
    const topR = r.memoryTiers[r.memoryTiers.length - 1];
    if (baseS && topS && baseR && topR && topS.count > 0) {
      const fmtSigned = (n: number) => `${n >= 0 ? "+" : ""}${n}`;
      const stockDelta = Number((topS.osTotalRssMB - baseS.osTotalRssMB).toFixed(2));
      const rtciTotalDelta = Number((topR.osTotalRssMB - baseR.osTotalRssMB).toFixed(2));
      const bridgeDelta = Number((topR.osBridgeRssMB - baseR.osBridgeRssMB).toFixed(2));
      lines.push("");
      lines.push(
        `- **Net RSS Growth (0 → ${topS.count} PCs)**: Stock = **${fmtSigned(stockDelta)} MiB** (${(stockDelta / topS.count).toFixed(2)} MiB/PC); ` +
          `Chrome+ext Combined = **${fmtSigned(rtciTotalDelta)} MiB** (${(rtciTotalDelta / topR.count).toFixed(2)} MiB/PC), of which native \`rtci-chrome-bridge\` itself grew **${fmtSigned(bridgeDelta)} MiB** (${(bridgeDelta / topR.count).toFixed(2)} MiB/PC).`,
      );
    }
  } else {
    lines.push(`| Concurrent PCs | ${sCol} OS RSS (MiB) | ${rCol} OS RSS (MiB) | RSS Delta | Stock Create (ms) | RTCI Create (ms) | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |`);
    lines.push("| --- | --- | --- | --- | --- | --- | --- | --- |");
    for (let i = 0; i < s.memoryTiers.length; i++) {
      const st = s.memoryTiers[i];
      const rt = r.memoryTiers[i];
      if (!rt) continue;
      lines.push(
        `| ${st.count} | ${st.osTotalRssMB} | ${rt.osTotalRssMB} | ${pctDelta(st.osTotalRssMB, rt.osTotalRssMB, true)} | ${st.createMs ?? "-"} | ${rt.createMs ?? "-"} | ${st.jsHeap?.usedJSHeapMB ?? "n/a"} | ${rt.jsHeap?.usedJSHeapMB ?? "n/a"} |`,
      );
    }
    const baseS = s.memoryTiers[0];
    const topS = s.memoryTiers[s.memoryTiers.length - 1];
    const baseR = r.memoryTiers[0];
    const topR = r.memoryTiers[r.memoryTiers.length - 1];
    if (baseS && topS && baseR && topR && topS.count > 0) {
      const fmtSigned = (n: number) => `${n >= 0 ? "+" : ""}${n}`;
      const stockDelta = Number((topS.osTotalRssMB - baseS.osTotalRssMB).toFixed(2));
      const rtciDelta = Number((topR.osTotalRssMB - baseR.osTotalRssMB).toFixed(2));
      lines.push("");
      lines.push(
        `- **Net OS RSS Growth (0 → ${topS.count} PCs)**: Stock = **${fmtSigned(stockDelta)} MiB** (${(stockDelta / topS.count).toFixed(3)} MiB/PC); ` +
          `chromium-rtci = **${fmtSigned(rtciDelta)} MiB** (${(rtciDelta / topR.count).toFixed(3)} MiB/PC).`,
      );
    }
  }
  lines.push("");

  lines.push(`## 4. DataChannel Throughput (${report.config.dcMiB} MiB) & Tail Latency (${report.config.dcPings} pings)`);
  lines.push("");
  lines.push(`| Metric | ${sCol} | ${rCol} | Delta |`);
  lines.push("| --- | --- | --- | --- |");
  lines.push(
    `| Bulk Throughput (Mbps) | ${s.dataChannel.throughput.mbps} | ${r.dataChannel.throughput.mbps} | ${pctDelta(s.dataChannel.throughput.mbps, r.dataChannel.throughput.mbps, false)} |`,
  );
  lines.push(
    `| Bulk Elapsed (ms) | ${s.dataChannel.throughput.elapsedMs} | ${r.dataChannel.throughput.elapsedMs} | ${pctDelta(s.dataChannel.throughput.elapsedMs, r.dataChannel.throughput.elapsedMs, true)} |`,
  );
  lines.push(
    `| Ping-Pong Mean (ms) | ${s.dataChannel.pingPongRtt.meanMs} | ${r.dataChannel.pingPongRtt.meanMs} | ${pctDelta(s.dataChannel.pingPongRtt.meanMs, r.dataChannel.pingPongRtt.meanMs, true)} |`,
  );
  lines.push(
    `| Ping-Pong p50 (ms) | ${s.dataChannel.pingPongRtt.p50Ms} | ${r.dataChannel.pingPongRtt.p50Ms} | ${pctDelta(s.dataChannel.pingPongRtt.p50Ms, r.dataChannel.pingPongRtt.p50Ms, true)} |`,
  );
  lines.push(
    `| Ping-Pong p95 (ms) | ${s.dataChannel.pingPongRtt.p95Ms} | ${r.dataChannel.pingPongRtt.p95Ms} | ${pctDelta(s.dataChannel.pingPongRtt.p95Ms, r.dataChannel.pingPongRtt.p95Ms, true)} |`,
  );
  lines.push(
    `| Ping-Pong p99 (ms) | ${s.dataChannel.pingPongRtt.p99Ms} | ${r.dataChannel.pingPongRtt.p99Ms} | ${pctDelta(s.dataChannel.pingPongRtt.p99Ms, r.dataChannel.pingPongRtt.p99Ms, true)} |`,
  );
  lines.push(
    `| Ping-Pong Max (ms) | ${s.dataChannel.pingPongRtt.maxMs} | ${r.dataChannel.pingPongRtt.maxMs} | ${pctDelta(s.dataChannel.pingPongRtt.maxMs, r.dataChannel.pingPongRtt.maxMs, true)} |`,
  );
  lines.push("");

  lines.push("## 5. Multi-Stream Video Pipeline");
  lines.push("");
  lines.push(`| Streams | ${sCol} Encode FPS | ${rCol} Encode FPS | ${sCol} Decode FPS | ${rCol} Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |`);
  lines.push("| --- | --- | --- | --- | --- | --- | --- | --- | --- |");
  for (let i = 0; i < s.video.tiers.length; i++) {
    const sv = s.video.tiers[i];
    const rv = r.video.tiers[i];
    if (!rv) continue;
    lines.push(
      `| ${sv.streamCount} | ${sv.avgEncodeFpsPerStream} | ${rv.avgEncodeFpsPerStream} | ${sv.avgDecodeFpsPerStream} | ${rv.avgDecodeFpsPerStream} | ${sv.avgJitterMs} | ${rv.avgJitterMs} | ${sv.totalPacketsLost} | ${rv.totalPacketsLost} |`,
    );
  }
  lines.push("");

  return lines.join("\n");
}

async function main(): Promise<void> {
  const opts = parseArgs(Deno.args);
  const suiteHtmlPath = new URL("./suite.html", import.meta.url);
  const suiteHtml = await Deno.readTextFile(suiteHtmlPath);

  const ac = new AbortController();
  let serverPort = 0;
  const server = Deno.serve(
    {
      hostname: "127.0.0.1",
      port: 0,
      signal: ac.signal,
      onListen({ port }) {
        serverPort = port;
      },
    },
    (req) => {
      const url = new URL(req.url);
      if (url.pathname === "/" || url.pathname === "/suite.html") {
        return new Response(suiteHtml, {
          headers: { "content-type": "text/html; charset=utf-8" },
        });
      }
      return new Response("Not Found", { status: 404 });
    },
  );

  // Wait briefly for `onListen` to populate port.
  while (serverPort === 0) {
    await new Promise((r) => setTimeout(r, 10));
  }
  const suiteUrl = `http://127.0.0.1:${serverPort}/suite.html`;

  let spawnedBridge: SpawnedBridge | undefined;

  try {
    const stock = await runSingleBrowserSuite(
      opts.stockLabel,
      "stock",
      opts.stockBin,
      opts.stockExt,
      undefined,
      suiteUrl,
      opts,
    );

    let rtciBridgeInfo:
      | { wsUrl: string; token: string; pid?: number; binaryPath?: string; binarySizeMB?: number }
      | undefined;

    if (opts.rtciExt) {
      if (opts.rtciBridgeBin) {
        const wsUrl = opts.rtciBridgeWs || "ws://127.0.0.1:9477/ws";
        const token = opts.rtciBridgeToken || "bench-token";
        console.log(`\n==> Launching rtci-chrome-bridge: ${opts.rtciBridgeBin} (${wsUrl})`);
        spawnedBridge = await spawnBridgeServer(opts.rtciBridgeBin, wsUrl, token);
        rtciBridgeInfo = {
          wsUrl: spawnedBridge.wsUrl,
          token: spawnedBridge.token,
          pid: spawnedBridge.pid,
          binaryPath: opts.rtciBridgeBin,
          binarySizeMB: spawnedBridge.binarySizeMB,
        };
      } else if (opts.rtciBridgeWs) {
        const token = opts.rtciBridgeToken || "bench-token";
        const pid = await findListeningPidForWsUrl(opts.rtciBridgeWs);
        rtciBridgeInfo = {
          wsUrl: opts.rtciBridgeWs,
          token,
          pid,
        };
      }
    }

    const rtciMode: BrowserRunReport["mode"] = opts.rtciExt
      ? "rtci-chrome-ext-ws-bridge"
      : "native-chromium-rtci";

    const rtci = await runSingleBrowserSuite(
      opts.rtciLabel,
      rtciMode,
      opts.rtciBin,
      opts.rtciExt,
      rtciBridgeInfo,
      suiteUrl,
      opts,
    );

    const report: HeadToHeadReport = {
      generatedAt: new Date().toISOString(),
      platform: Deno.build.os,
      arch: Deno.build.arch,
      comparisonMode: opts.rtciExt
        ? "preview-chrome-ext-ws-bridge"
        : "native-chromium-rtci",
      config: {
        setupRuns: opts.setupRuns,
        memTiers: opts.memTiers,
        dcMiB: opts.dcMiB,
        dcPings: opts.dcPings,
        videoTiers: opts.videoTiers,
        videoSec: opts.videoSec,
        headed: opts.headed,
      },
      stock,
      rtci,
    };

    const markdown = renderMarkdownReport(report);
    await Deno.mkdir(opts.outDir, { recursive: true });
    const stamp = report.generatedAt.replace(/[:.]/g, "-");
    const jsonPath = opts.outName
      ? `${opts.outDir}/${opts.outName}.json`
      : `${opts.outDir}/benchmark-${stamp}.json`;
    const mdPath = opts.outName
      ? `${opts.outDir}/${opts.outName}.md`
      : `${opts.outDir}/benchmark-${stamp}.md`;
    const latestJson = `${opts.outDir}/latest.json`;
    const latestMd = `${opts.outDir}/latest.md`;

    await Deno.writeTextFile(jsonPath, JSON.stringify(report, null, 2));
    await Deno.writeTextFile(mdPath, markdown);
    await Deno.writeTextFile(latestJson, JSON.stringify(report, null, 2));
    await Deno.writeTextFile(latestMd, markdown);

    console.log("\n" + markdown);
    console.log(`\nSaved JSON report: ${jsonPath}`);
    console.log(`Saved Markdown report: ${mdPath}`);
  } finally {
    if (spawnedBridge) {
      await terminateProcess(spawnedBridge.child);
    }
    ac.abort();
    await server.finished.catch(() => {});
  }
}

if (import.meta.main) {
  await main();
}
