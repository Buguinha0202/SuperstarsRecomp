import crypto from "node:crypto";
import http from "node:http";
import path from "node:path";
import { fileURLToPath } from "node:url";

const MAX_BODY_BYTES = 81920; // 80 KB
const RATE_LIMIT_MAX = 5;
const RATE_LIMIT_WINDOW_MS = 10 * 60 * 1000; // 10 minutes
const DEDUPE_WINDOW_MS = 60 * 1000; // 60 seconds

const ipRequests = new Map();
const dedupeEntries = new Map();

function sendJson(res, statusCode, payload, extraHeaders = {}) {
  const body = JSON.stringify(payload);
  res.writeHead(statusCode, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store",
    ...extraHeaders,
  });
  res.end(body);
}

function sendHtml(res, statusCode, html) {
  res.writeHead(statusCode, {
    "Content-Type": "text/html; charset=utf-8",
    "Cache-Control": "no-store",
  });
  res.end(html);
}

function sanitizeText(input) {
  let s = String(input ?? "");
  // Strip control characters except \n and \t
  s = s.replace(/[\x00-\x08\x0B\x0C\x0E-\x1F\x7F]/g, "");
  // Redact user paths (Windows, macOS, Linux)
  s = s.replace(/([cC]:\\Users\\)([^\\/\s"'`)]+)/g, "C:\\Users\\<USER>");
  s = s.replace(/([cC]:\/Users\/)([^\\/\s"'`)]+)/g, "C:/Users/<USER>");
  s = s.replace(/(\/home\/)([^\\/\s"'`)]+)/g, "/home/<USER>");
  s = s.replace(/(\/Users\/)([^\\/\s"'`)]+)/g, "/Users/<USER>");
  return s;
}

function truncateText(str, maxLen) {
  if (str.length <= maxLen) return str;
  if (maxLen <= 3) return str.slice(0, maxLen);
  return str.slice(0, maxLen - 3) + "...";
}

function getClientIp(req) {
  const xff = req.headers["x-forwarded-for"];
  if (typeof xff === "string" && xff.trim().length > 0) {
    return xff.split(",")[0].trim();
  }
  return req.socket?.remoteAddress || "unknown";
}

function pruneMaps(now) {
  for (const [ip, timestamps] of ipRequests.entries()) {
    const fresh = timestamps.filter((t) => now - t < RATE_LIMIT_WINDOW_MS);
    if (fresh.length === 0) {
      ipRequests.delete(ip);
    } else {
      ipRequests.set(ip, fresh);
    }
  }
  for (const [key, ts] of dedupeEntries.entries()) {
    if (now - ts >= DEDUPE_WINDOW_MS) {
      dedupeEntries.delete(key);
    }
  }
}

function readJsonBody(req) {
  if (req.body !== undefined) {
    if (typeof req.body === "string" || Buffer.isBuffer(req.body)) {
      const raw = typeof req.body === "string" ? req.body : req.body.toString("utf8");
      if (Buffer.byteLength(raw, "utf8") > MAX_BODY_BYTES) {
        const err = new Error("Payload too large (max 80 KB).");
        err.statusCode = 413;
        return Promise.reject(err);
      }
      if (!raw.trim()) {
        const err = new Error("Empty JSON body.");
        err.statusCode = 400;
        return Promise.reject(err);
      }
      try {
        return Promise.resolve(JSON.parse(raw));
      } catch {
        const err = new Error("Invalid JSON body.");
        err.statusCode = 400;
        return Promise.reject(err);
      }
    }
    if (req.body && typeof req.body === "object") {
      if (Buffer.byteLength(JSON.stringify(req.body), "utf8") > MAX_BODY_BYTES) {
        const err = new Error("Payload too large (max 80 KB).");
        err.statusCode = 413;
        return Promise.reject(err);
      }
      return Promise.resolve(req.body);
    }
    const err = new Error("Body must be a JSON object.");
    err.statusCode = 400;
    return Promise.reject(err);
  }

  return new Promise((resolve, reject) => {
    const chunks = [];
    let totalBytes = 0;
    let settled = false;

    const fail = (status, message) => {
      if (settled) return;
      settled = true;
      const err = new Error(message);
      err.statusCode = status;
      reject(err);
    };

    req.on("data", (chunk) => {
      if (settled) return;
      totalBytes += chunk.length;
      if (totalBytes > MAX_BODY_BYTES) {
        chunks.length = 0;
        req.resume();
        fail(413, "Payload too large (max 80 KB).");
        return;
      }
      chunks.push(chunk);
    });

    req.on("end", () => {
      if (settled) return;
      settled = true;
      const raw = Buffer.concat(chunks).toString("utf8");
      if (!raw.trim()) {
        const err = new Error("Empty JSON body.");
        err.statusCode = 400;
        reject(err);
        return;
      }
      try {
        resolve(JSON.parse(raw));
      } catch {
        const err = new Error("Invalid JSON body.");
        err.statusCode = 400;
        reject(err);
      }
    });

    req.on("error", () => {
      fail(400, "Failed to read request body.");
    });
  });
}

function isValidWebhookUrl(url) {
  return (
    typeof url === "string" &&
    (url.startsWith("https://discord.com/api/webhooks/") ||
      url.startsWith("https://discordapp.com/api/webhooks/"))
  );
}

function sanitizeFilename(rawName, fallback) {
  const base = path.posix.basename(String(rawName || "").replace(/\\/g, "/"));
  const cleaned = base.replace(/[^A-Za-z0-9._-]/g, "_");
  if (!cleaned || cleaned === "." || cleaned === "..") return fallback;
  return cleaned.endsWith(".txt") ? cleaned : `${cleaned}.txt`;
}

function createHandler(options = {}) {
  const { webhookForwarder = null } = options;

  return async function handler(req, res) {
    const urlPath = (req.url || "/").split("?")[0];

    if (req.method === "GET" && (urlPath === "/" || urlPath === "/api/index")) {
      sendHtml(
        res,
        200,
        `<!doctype html>
<html lang="en">
<head><meta charset="utf-8"><title>SuperstarsRecomp Report Bridge</title></head>
<body style="font-family:system-ui,sans-serif;max-width:560px;margin:48px auto;padding:0 16px;color:#1f2937">
  <h1>SuperstarsRecomp Report Bridge</h1>
  <p>Status: <strong>OK</strong></p>
  <p>Health endpoint: <code>/api/health</code></p>
</body>
</html>`
      );
      return;
    }

    if (req.method === "GET" && urlPath === "/api/health") {
      sendJson(res, 200, {
        ok: true,
        service: "superstarsrecomp-report-bridge",
        configured: isValidWebhookUrl(process.env.DISCORD_WEBHOOK_URL),
      });
      return;
    }

    if (urlPath !== "/api/report") {
      sendJson(res, 404, { ok: false, error: "Not found." });
      return;
    }

    if (req.method === "OPTIONS") {
      res.writeHead(204, {
        "Access-Control-Allow-Methods": "POST, OPTIONS",
        "Access-Control-Allow-Headers": "Content-Type, X-Recomp-Client, X-Recomp-Token",
        "Cache-Control": "no-store",
      });
      res.end();
      return;
    }

    if (req.method !== "POST") {
      sendJson(res, 405, { ok: false, error: "Method not allowed." });
      return;
    }

    const clientHeader = req.headers["x-recomp-client"];
    if (clientHeader !== "SuperstarsRecomp") {
      sendJson(res, 403, { ok: false, error: "Forbidden client." });
      return;
    }

    const requiredToken = process.env.REPORT_APP_TOKEN;
    if (requiredToken && req.headers["x-recomp-token"] !== requiredToken) {
      sendJson(res, 403, { ok: false, error: "Invalid app token." });
      return;
    }

    let body;
    try {
      body = await readJsonBody(req);
    } catch (err) {
      sendJson(res, err.statusCode || 400, { ok: false, error: err.message });
      return;
    }

    if (!body || typeof body !== "object" || Array.isArray(body)) {
      sendJson(res, 400, { ok: false, error: "Body must be a JSON object." });
      return;
    }

    const type = typeof body.type === "string" ? body.type.trim() : "";
    if (type !== "crash" && type !== "bug") {
      sendJson(res, 400, { ok: false, error: "Field 'type' must be 'crash' or 'bug'." });
      return;
    }

    const requiredFields = ["version", "os", "gpu", "reason"];
    for (const field of requiredFields) {
      if (typeof body[field] !== "string" || body[field].trim().length === 0) {
        sendJson(res, 400, { ok: false, error: `Missing or empty required field '${field}'.` });
        return;
      }
    }

    const version = truncateText(sanitizeText(body.version).trim(), 64);
    const os = truncateText(sanitizeText(body.os).trim(), 64);
    const gpu = truncateText(sanitizeText(body.gpu).trim(), 128);
    const driver = truncateText(sanitizeText(body.driver || "").trim(), 128);
    const activeNro = truncateText(sanitizeText(body.active_nro || "None (Main Menu / Board)").trim(), 128);
    const settings = truncateText(sanitizeText(body.settings || "").trim(), 1000);
    const reason = truncateText(sanitizeText(body.reason).trim(), 250);
    const userNote = truncateText(sanitizeText(body.user_note || "").trim(), 300);
    const breadcrumbs = truncateText(sanitizeText(body.breadcrumbs || "").trim(), 1500);
    const reportText = truncateText(sanitizeText(body.report_text || "").trim(), 65536);

    const now = Date.now();
    pruneMaps(now);
    const ip = getClientIp(req);

    const dedupeKey = `${ip}|${type}|${version}|${activeNro}|${reason}`;
    const lastSeen = dedupeEntries.get(dedupeKey);
    if (lastSeen && now - lastSeen < DEDUPE_WINDOW_MS) {
      sendJson(res, 429, { ok: false, error: "Duplicate report recently submitted." });
      return;
    }

    const timestamps = ipRequests.get(ip) || [];
    if (timestamps.length >= RATE_LIMIT_MAX) {
      const oldest = timestamps[0];
      const retryAfterSec = Math.max(1, Math.ceil((RATE_LIMIT_WINDOW_MS - (now - oldest)) / 1000));
      sendJson(
        res,
        429,
        { ok: false, error: "Rate limit exceeded. Try again later." },
        { "Retry-After": String(retryAfterSec) }
      );
      return;
    }

    timestamps.push(now);
    ipRequests.set(ip, timestamps);
    dedupeEntries.set(dedupeKey, now);

    const reportId = "SR-" + crypto.randomBytes(3).toString("hex").toUpperCase();
    const nroLabel = activeNro || "General";
    const titlePrefix = type === "crash" ? "[Crash]" : "[Bug]";
    const embedTitle = truncateText(`${titlePrefix} ${nroLabel} — ${version}`, 250);
    const embedColor = type === "crash" ? 0xe74c3c : 0xf39c12;
    const embedDescription = userNote
      ? `**Player note:** ${userNote}\n\n**Reason:** \`${reason}\``
      : `**Reason:** \`${reason}\``;

    const fields = [
      { name: "Report ID", value: reportId, inline: true },
      { name: "Version", value: version, inline: true },
      { name: "OS", value: os, inline: true },
      { name: "GPU", value: gpu, inline: true },
    ];
    if (driver) fields.push({ name: "Driver", value: driver, inline: true });
    fields.push({ name: "Active NRO", value: activeNro, inline: true });
    if (settings) fields.push({ name: "Settings", value: truncateText(settings, 1000), inline: false });
    if (breadcrumbs) {
      const bcBlock = "```text\n" + truncateText(breadcrumbs, 980) + "\n```";
      fields.push({ name: "Recent Key Events", value: bcBlock, inline: false });
    }

    const payloadJson = {
      username: "SuperstarsRecomp Reporter",
      allowed_mentions: { parse: [] },
      embeds: [
        {
          color: embedColor,
          title: embedTitle,
          description: embedDescription,
          fields,
          timestamp: new Date(now).toISOString(),
        },
      ],
    };

    const defaultFilename = `${type}_${reportId}.txt`;
    const attachmentName = sanitizeFilename(body.report_filename, defaultFilename);
    const noteHeader = userNote ? `Player Note: ${userNote}\n\n` : "";
    const attachmentText = noteHeader + (reportText || `${titlePrefix} ${reason}`);

    if (typeof webhookForwarder === "function") {
      try {
        await webhookForwarder({ payloadJson, attachmentName, attachmentText, reportId });
        sendJson(res, 200, { ok: true, report_id: reportId });
      } catch (err) {
        sendJson(res, 502, { ok: false, error: err?.message || "Webhook forwarder failed." });
      }
      return;
    }

    if (!process.env.VERCEL && process.env.REPORT_DRY_RUN === "1") {
      console.log(`[dry-run] report=${reportId} type=${type} nro=${activeNro} version=${version}`);
      sendJson(res, 200, { ok: true, report_id: reportId, dry_run: true });
      return;
    }

    const webhookUrl = process.env.DISCORD_WEBHOOK_URL;
    if (!isValidWebhookUrl(webhookUrl)) {
      sendJson(res, 503, { ok: false, error: "Report bridge not configured." });
      return;
    }

    const formData = new FormData();
    formData.append("payload_json", JSON.stringify(payloadJson));
    formData.append("files[0]", new Blob([attachmentText], { type: "text/plain; charset=utf-8" }), attachmentName);

    const targetUrl = webhookUrl + (webhookUrl.includes("?") ? "&wait=true" : "?wait=true");
    try {
      const resp = await fetch(targetUrl, {
        method: "POST",
        body: formData,
        signal: AbortSignal.timeout(10000),
      });
      if (resp.status === 429) {
        sendJson(res, 429, { ok: false, error: "Discord rate limit reached. Try again later." });
        return;
      }
      if (!resp.ok) {
        sendJson(res, 502, { ok: false, error: `Discord webhook returned HTTP ${resp.status}.` });
        return;
      }
      sendJson(res, 200, { ok: true, report_id: reportId });
    } catch {
      sendJson(res, 502, { ok: false, error: "Failed to reach Discord webhook." });
    }
  };
}

export function createAppServer(options = {}) {
  return http.createServer(createHandler(options));
}

const defaultHandler = createHandler();
export default defaultHandler;

const thisFile = fileURLToPath(import.meta.url);
const isMain = process.argv[1] && path.resolve(process.argv[1]) === path.resolve(thisFile);
if (isMain && !process.env.VERCEL) {
  const port = Number(process.env.PORT || 8787);
  const host = process.env.HOST || "127.0.0.1";
  const server = createAppServer();
  server.listen(port, host, () => {
    const addr = server.address();
    const actualPort = typeof addr === "object" && addr ? addr.port : port;
    console.log(`SuperstarsRecomp report bridge listening on http://${host}:${actualPort}`);
  });
}
