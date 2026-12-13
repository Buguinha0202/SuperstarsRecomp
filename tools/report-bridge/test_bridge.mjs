import assert from "node:assert/strict";
import { createAppServer } from "./server.mjs";

async function runTests() {
  const forwarded = [];
  const server = createAppServer({
    webhookForwarder: async (payload) => {
      forwarded.push(payload);
    },
  });

  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const { port } = server.address();
  const baseUrl = `http://127.0.0.1:${port}`;

  try {
    // 1. GET / -> 200 text/html
    {
      const res = await fetch(`${baseUrl}/`);
      assert.equal(res.status, 200);
      const ct = res.headers.get("content-type") || "";
      assert.match(ct, /text\/html/i);
      const html = await res.text();
      assert.match(html, /SuperstarsRecomp Report Bridge/);
    }

    // 2. GET /api/health -> 200 JSON { ok: true }
    {
      const res = await fetch(`${baseUrl}/api/health`);
      assert.equal(res.status, 200);
      const data = await res.json();
      assert.equal(data.ok, true);
      assert.equal(data.service, "superstarsrecomp-report-bridge");
    }

    // 3. POST /api/report without X-Recomp-Client -> 403
    {
      const res = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ type: "bug", version: "0.5.2", os: "Windows", gpu: "RTX", reason: "test" }),
      });
      assert.equal(res.status, 403);
    }

    // 4. POST /api/report invalid JSON or missing required fields -> 400
    {
      const badJsonRes = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: "{not-valid-json",
      });
      assert.equal(badJsonRes.status, 400);

      const missingRes = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: JSON.stringify({ type: "crash", version: "0.5.2" }),
      });
      assert.equal(missingRes.status, 400);
    }

    // 5. POST /api/report > 80 KB -> 413
    {
      const bigBody = JSON.stringify({
        type: "crash",
        version: "0.5.2",
        os: "Windows",
        gpu: "RTX 3060",
        reason: "Too big",
        report_text: "A".repeat(90000),
      });
      const res = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: bigBody,
      });
      assert.equal(res.status, 413);
    }

    // 6. Valid POST /api/report -> 200, SR- ID, allowed_mentions [], user sanitized
    const validPayload = {
      type: "crash",
      version: "v0.5.2",
      os: "Windows",
      gpu: "NVIDIA GeForce RTX 3060",
      driver: "560.94",
      active_nro: "nro_hsmg601",
      settings: "win=1920x1080 fs=1",
      reason: "GPU hang at C:\\Users\\Joao\\AppData",
      user_note: "travou @everyone em C:\\Users\\Joao\\save",
      breadcrumbs: "ro: loaded nro_hsmg601\nGPU hang",
      report_filename: "crash_20261213_133000.txt",
      report_text: "Log line in /home/Joao/games/mps/save\nFatal error!",
    };
    {
      const res = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: JSON.stringify(validPayload),
      });
      assert.equal(res.status, 200);
      const data = await res.json();
      assert.equal(data.ok, true);
      assert.match(data.report_id, /^SR-[A-F0-9]{6}$/);

      assert.equal(forwarded.length, 1);
      const sent = forwarded[0];
      assert.deepEqual(sent.payloadJson.allowed_mentions, { parse: [] });
      assert.equal(sent.attachmentName, "crash_20261213_133000.txt");
      assert.ok(!sent.payloadJson.embeds[0].description.includes("Joao"), "Username must be redacted in embed");
      assert.ok(sent.payloadJson.embeds[0].description.includes("<USER>"));
      assert.ok(!sent.attachmentText.includes("Joao"), "Username must be redacted in attachment");
      assert.ok(sent.attachmentText.includes("Player Note:"));
      assert.ok(sent.attachmentText.includes("Fatal error!"));
    }

    // 7. Dedupe (< 60s) and Rate Limit (> 5 distinct reports) -> 429
    {
      const dupRes = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: JSON.stringify(validPayload),
      });
      assert.equal(dupRes.status, 429);

      for (let i = 1; i <= 4; i++) {
        const okRes = await fetch(`${baseUrl}/api/report`, {
          method: "POST",
          headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
          body: JSON.stringify({
            ...validPayload,
            type: "bug",
            reason: `Distinct bug #${i}`,
          }),
        });
        assert.equal(okRes.status, 200);
      }

      const rateLimitedRes = await fetch(`${baseUrl}/api/report`, {
        method: "POST",
        headers: { "Content-Type": "application/json", "X-Recomp-Client": "SuperstarsRecomp" },
        body: JSON.stringify({
          ...validPayload,
          type: "bug",
          reason: "Distinct bug #6 (should hit rate limit)",
        }),
      });
      assert.equal(rateLimitedRes.status, 429);
      assert.ok(rateLimitedRes.headers.get("retry-after"));
    }

    console.log("All 7 report-bridge tests passed!");
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

runTests().catch((err) => {
  console.error(err);
  process.exit(1);
});
