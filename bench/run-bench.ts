#!/usr/bin/env -S deno run -A
/**
 * Apples-to-apples benchmark runner: `chromium-rtci` vs stock Chromium.
 *
 * Launches two Chromium binaries side-by-side via Chrome DevTools Protocol
 * (CDP over WebSocket), serves `bench/suite.html` on localhost, runs all 5
 * live browser benchmarks, measures REAL OS RSS (`ps -o rss=`) across renderer
 * + network/utility processes at 0 -> 1 -> 10 -> 25 -> 50 concurrent PCs,
 * compares binary sizes, and writes a Markdown + JSON report to `bench/results/`.
 *
 * Usage:
 *   deno run -A bench/run-bench.ts \
 *     --stock /path/to/stock/chrome \
 *     --rtci  /path/to/chromium-rtci/chrome \
 *     [--setup-runs 20] [--dc-mib 10] [--dc-pings 500] [--video-sec 4] [--headed]
 */

interface CliOptions {
  stockBin: string;
  rtciBin: string;
  stockLabel: string;
  rtciLabel: string;
  stockExt?: string;
  rtciExt?: string;
  setupRuns: number;
  memTiers: number[];
  dcMiB: number;
  dcPings: number;
  videoTiers: number[];
  videoSec: number;
  headed: boolean;
  outDir: string;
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
  binaryPath: string;
  binarySizeBytes: number;
  binarySizeMB: number;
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
  config: {
    setupRuns: number;
    memTiers: number[];
    dcMiB: number;
    dcPings: number;
    videoTiers: number[];
    videoSec: number;
  };
  stock: BrowserRunReport;
  rtci: BrowserRunReport;
}

function parseArgs(args: string[]): CliOptions {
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
        break;
      case "--rtci-label":
        opts.rtciLabel = next();
        break;
      case "--stock-ext":
        opts.stockExt = next();
        break;
      case "--rtci-ext":
        opts.rtciExt = next();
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
      case "--headed":
        opts.headed = true;
        break;
      case "-h":
      case "--help":
        console.log(
          `Usage: deno run -A bench/run-bench.ts --stock <path> --rtci <path> [options]\n` +
            `Options:\n` +
            `  --stock <path>         Path to stock Chromium / Chrome binary\n` +
            `  --rtci <path>          Path to chromium-rtci binary\n` +
            `  --stock-ext <dir>      Optional unpacked extension for stock run\n` +
            `  --rtci-ext <dir>       Optional unpacked extension for rtci run\n` +
            `  --setup-runs <n>       Call setup iterations (default: 20)\n` +
            `  --mem-tiers <csv>      Concurrent PC tiers (default: 1,10,25,50)\n` +
            `  --dc-mib <n>           DataChannel bulk transfer MiB (default: 10)\n` +
            `  --dc-pings <n>         DataChannel ping-pong count (default: 500)\n` +
            `  --video-tiers <csv>    Concurrent video streams (default: 1,4,8)\n` +
            `  --video-sec <n>        Seconds per video tier (default: 4)\n` +
            `  --headed               Run with visible browser window (required for extensions)\n` +
            `  --out-dir <dir>        Output directory for reports (default: bench/results)`,
        );
        Deno.exit(0);
        break;
      default:
        throw new Error(`Unknown argument: ${a}`);
    }
  }

  if (!opts.stockBin || !opts.rtciBin) {
    throw new Error("Both --stock <path> and --rtci <path> are required. Run with --help for usage.");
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
  const stat = await Deno.stat(binPath);
  if (stat.isFile) {
    return stat.size;
  }
  // If passed a macOS .app bundle directory, sum executable + framework sizes.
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

/**
 * Samples real OS RSS (in KiB -> MiB) across the entire Chromium process tree
 * rooted at `rootPid` (browser + renderer + network/utility + GPU processes)
 * using POSIX `ps -axo pid=,ppid=,rss=,comm=`.
 */
async function sampleProcessTreeRss(rootPid: number): Promise<{
  processCount: number;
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

  let totalKB = 0;
  let helperKB = 0;
  let count = 0;
  for (const p of procs) {
    if (!treePids.has(p.pid)) continue;
    count++;
    totalKB += p.rssKB;
    if (p.pid !== rootPid) {
      helperKB += p.rssKB;
    }
  }

  return {
    processCount: count,
    totalRssMB: Number((totalKB / 1024).toFixed(2)),
    rendererAndHelperRssMB: Number((helperKB / 1024).toFixed(2)),
  };
}

async function launchBrowserAndConnect(
  binaryPath: string,
  opts: { headed: boolean; extensionDir?: string },
): Promise<{
  child: Deno.ChildProcess;
  cdp: CdpClient;
  sessionId: string;
  userDataDir: string;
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
    "--no-sandbox",
  ];

  if (!opts.headed && !opts.extensionDir) {
    args.push("--headless=new");
  }
  if (opts.extensionDir) {
    args.push(
      `--disable-extensions-except=${opts.extensionDir}`,
      `--load-extension=${opts.extensionDir}`,
    );
  }
  args.push("about:blank");

  const command = new Deno.Command(binaryPath, {
    args,
    stdout: "null",
    stderr: "piped",
  });
  const child = command.spawn();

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

  const cdp = await CdpClient.connect(wsUrl);
  const created = await cdp.send("Target.createTarget", { url: "about:blank" });
  const targetId = String(created.targetId);
  const attached = await cdp.send("Target.attachToTarget", { targetId, flatten: true });
  const sessionId = String(attached.sessionId);
  await cdp.send("Page.enable", {}, sessionId);
  await cdp.send("Runtime.enable", {}, sessionId);

  return { child, cdp, sessionId, userDataDir };
}

async function runSingleBrowserSuite(
  label: string,
  binaryPath: string,
  extensionDir: string | undefined,
  suiteUrl: string,
  opts: CliOptions,
): Promise<BrowserRunReport> {
  console.log(`\n==> Running benchmark suite on: ${label}`);
  console.log(`    Binary: ${binaryPath}`);

  const binarySizeBytes = await measureBinarySizeBytes(binaryPath);
  const binarySizeMB = Number((binarySizeBytes / (1024 * 1024)).toFixed(2));
  console.log(`    Binary size: ${binarySizeMB} MiB`);

  const { child, cdp, sessionId, userDataDir } = await launchBrowserAndConnect(binaryPath, {
    headed: opts.headed,
    extensionDir,
  });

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
    const memoryTiers: MemoryTierSample[] = [];
    const tiersToMeasure = [0, ...opts.memTiers];
    for (const tier of tiersToMeasure) {
      const snap = await cdp.evaluate<{ count: number; createMs?: number; jsHeap: JsHeapSample | null }>(
        `window.__rtciBenchSetMemoryTier(${tier})`,
        sessionId,
      );
      // Let allocator / OS settle briefly before sampling `ps`.
      await new Promise((r) => setTimeout(r, 200));
      const rss = await sampleProcessTreeRss(child.pid);
      memoryTiers.push({
        count: snap.count,
        createMs: snap.createMs,
        jsHeap: snap.jsHeap,
        osProcessCount: rss.processCount,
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
      binaryPath,
      binarySizeBytes,
      binarySizeMB,
      fingerprint,
      callSetup,
      memoryTiers,
      dataChannel,
      video,
    };
  } finally {
    cdp.close();
    try {
      child.kill("SIGTERM");
    } catch {
      // already exited
    }
    await child.status.catch(() => {});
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
  const lines: string[] = [];

  lines.push(`# Head-to-Head Benchmark: \`chromium-rtci\` vs Stock Chromium`);
  lines.push("");
  lines.push(`- **Generated**: ${report.generatedAt}`);
  lines.push(`- **Host**: ${report.platform} / ${report.arch}`);
  lines.push(`- **Stock**: ${s.label} (\`${s.binaryPath}\`, ${s.binarySizeMB} MiB)`);
  lines.push(`- **RTCI**: ${r.label} (\`${r.binaryPath}\`, ${r.binarySizeMB} MiB)`);
  lines.push("");

  lines.push("## 1. Engine Fingerprint & Binary Size");
  lines.push("");
  lines.push("| Metric | Stock Chromium | chromium-rtci |");
  lines.push("| --- | --- | --- |");
  lines.push(`| Binary Size | ${s.binarySizeMB} MiB | ${r.binarySizeMB} MiB (${pctDelta(s.binarySizeMB, r.binarySizeMB, true)}) |`);
  lines.push(`| DTLS Version | \`${s.fingerprint.dtlsVersion ?? "n/a"}\` | \`${r.fingerprint.dtlsVersion ?? "n/a"}\` |`);
  lines.push(`| DTLS Cipher | \`${s.fingerprint.dtlsCipher ?? "n/a"}\` | \`${r.fingerprint.dtlsCipher ?? "n/a"}\` |`);
  lines.push(`| TLS Key Exchange Group | \`${s.fingerprint.tlsGroup ?? "n/a"}\` | \`${r.fingerprint.tlsGroup ?? "n/a"}\` |`);
  lines.push(`| SRTP Cipher | \`${s.fingerprint.srtpCipher ?? "n/a"}\` | \`${r.fingerprint.srtpCipher ?? "n/a"}\` |`);
  lines.push(`| Candidate Types | ${s.fingerprint.candidateTypes.join(", ") || "n/a"} | ${r.fingerprint.candidateTypes.join(", ") || "n/a"} |`);
  lines.push("");

  lines.push(`## 2. Call Setup Latency (${report.config.setupRuns} consecutive calls)`);
  lines.push("");
  lines.push("| Metric | Stock Chromium | chromium-rtci | Delta |");
  lines.push("| --- | --- | --- | --- |");
  lines.push(`| p50 (ms) | ${s.callSetup.p50Ms} | ${r.callSetup.p50Ms} | ${pctDelta(s.callSetup.p50Ms, r.callSetup.p50Ms, true)} |`);
  lines.push(`| p95 (ms) | ${s.callSetup.p95Ms} | ${r.callSetup.p95Ms} | ${pctDelta(s.callSetup.p95Ms, r.callSetup.p95Ms, true)} |`);
  lines.push(`| p99 (ms) | ${s.callSetup.p99Ms} | ${r.callSetup.p99Ms} | ${pctDelta(s.callSetup.p99Ms, r.callSetup.p99Ms, true)} |`);
  lines.push(`| Mean (ms) | ${s.callSetup.meanMs} | ${r.callSetup.meanMs} | ${pctDelta(s.callSetup.meanMs, r.callSetup.meanMs, true)} |`);
  lines.push(`| Failures | ${s.callSetup.failures} | ${r.callSetup.failures} | - |`);
  lines.push("");

  lines.push("## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)");
  lines.push("");
  lines.push("| Concurrent PCs | Stock OS RSS (MiB) | RTCI OS RSS (MiB) | RSS Delta | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |");
  lines.push("| --- | --- | --- | --- | --- | --- |");
  for (let i = 0; i < s.memoryTiers.length; i++) {
    const st = s.memoryTiers[i];
    const rt = r.memoryTiers[i];
    if (!rt) continue;
    lines.push(
      `| ${st.count} | ${st.osTotalRssMB} | ${rt.osTotalRssMB} | ${pctDelta(st.osTotalRssMB, rt.osTotalRssMB, true)} | ${st.jsHeap?.usedJSHeapMB ?? "n/a"} | ${rt.jsHeap?.usedJSHeapMB ?? "n/a"} |`,
    );
  }
  lines.push("");

  lines.push(`## 4. DataChannel Throughput (${report.config.dcMiB} MiB) & Tail Latency (${report.config.dcPings} pings)`);
  lines.push("");
  lines.push("| Metric | Stock Chromium | chromium-rtci | Delta |");
  lines.push("| --- | --- | --- | --- |");
  lines.push(
    `| Bulk Throughput (Mbps) | ${s.dataChannel.throughput.mbps} | ${r.dataChannel.throughput.mbps} | ${pctDelta(s.dataChannel.throughput.mbps, r.dataChannel.throughput.mbps, false)} |`,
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
  lines.push("");

  lines.push("## 5. Multi-Stream Video Pipeline");
  lines.push("");
  lines.push("| Streams | Stock Decode FPS/stream | RTCI Decode FPS/stream | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |");
  lines.push("| --- | --- | --- | --- | --- | --- | --- |");
  for (let i = 0; i < s.video.tiers.length; i++) {
    const sv = s.video.tiers[i];
    const rv = r.video.tiers[i];
    if (!rv) continue;
    lines.push(
      `| ${sv.streamCount} | ${sv.avgDecodeFpsPerStream} | ${rv.avgDecodeFpsPerStream} | ${sv.avgJitterMs} | ${rv.avgJitterMs} | ${sv.totalPacketsLost} | ${rv.totalPacketsLost} |`,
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

  try {
    const stock = await runSingleBrowserSuite(
      opts.stockLabel,
      opts.stockBin,
      opts.stockExt,
      suiteUrl,
      opts,
    );
    const rtci = await runSingleBrowserSuite(
      opts.rtciLabel,
      opts.rtciBin,
      opts.rtciExt,
      suiteUrl,
      opts,
    );

    const report: HeadToHeadReport = {
      generatedAt: new Date().toISOString(),
      platform: Deno.build.os,
      arch: Deno.build.arch,
      config: {
        setupRuns: opts.setupRuns,
        memTiers: opts.memTiers,
        dcMiB: opts.dcMiB,
        dcPings: opts.dcPings,
        videoTiers: opts.videoTiers,
        videoSec: opts.videoSec,
      },
      stock,
      rtci,
    };

    const markdown = renderMarkdownReport(report);
    await Deno.mkdir(opts.outDir, { recursive: true });
    const stamp = report.generatedAt.replace(/[:.]/g, "-");
    const jsonPath = `${opts.outDir}/benchmark-${stamp}.json`;
    const mdPath = `${opts.outDir}/benchmark-${stamp}.md`;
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
    ac.abort();
    await server.finished.catch(() => {});
  }
}

if (import.meta.main) {
  await main();
}
