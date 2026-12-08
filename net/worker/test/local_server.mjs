// The netplay Worker on a local port, in plain node (no wrangler, no network): for the game's co-op tests.
//   node net/worker/test/local_server.mjs [--port 8787] [--turn turn:127.0.0.1:3479 --user U --pass P] [--log]
//        [--config netplay.local.json] [--key HEX] [--spots FILE] [--unsigned] [--playdata DIR]
// The handshake (wnet2) runs as deployed: the app key and the disc spot table come from --config (a netplay.local.json:
// app_key, disc_spots; tools/netplay_keys.py), or --key / --spots (a JSON array); --unsigned serves unsigned requests
// (ALLOW_UNSIGNED=1) when no key is given. CF-Connecting-IP is the socket's address, as Cloudflare sets it.
// Durable Objects are the in-memory stubs of worker_test.mjs (state lives in this process only). /ice answers
// with the given TURN server (a local relay, e.g. the runner's `HULK_COOP_TURN_SERVER` test relay) or, without
// --turn, with no servers at all (host candidates only: loopback and LAN). Prints "listening <port>" when ready.
import http from "node:http";
import fs from "node:fs";
import worker, { Room, Quota, Reports, hooks } from "../src/index.js";

if (!globalThis.crypto) globalThis.crypto = (await import("node:crypto")).webcrypto;

const args = process.argv.slice(2);
const opt = (name, dflt) => {
  const i = args.indexOf(name);
  return i >= 0 && i + 1 < args.length ? args[i + 1] : dflt;
};
const port = Number(opt("--port", "8787"));
const turn = opt("--turn", null);
const log = args.includes("--log");     // (one line a request)

class MemStorage {
  constructor() { this.map = new Map(); this.alarmAt = null; }
  async get(k) { return this.map.has(k) ? structuredClone(this.map.get(k)) : undefined; }
  async put(k, v) { this.map.set(k, structuredClone(v)); }
  async delete(k) { return this.map.delete(k); }
  async deleteAll() { this.map.clear(); this.alarmAt = null; }
  async setAlarm(t) { this.alarmAt = t; }
  async getAlarm() { return this.alarmAt; }
}
function namespace(Cls, env) {
  const objects = new Map();
  // one request at a time per object, as Durable Objects run them
  return {
    idFromName: (name) => name,
    get(id) {
      if (!objects.has(id)) objects.set(id, { obj: new Cls({ storage: new MemStorage() }, env), chain: Promise.resolve() });
      const o = objects.get(id);
      return {
        fetch: (url, init) => {
          const p = o.chain.then(() => o.obj.fetch(new Request(url, init)));
          o.chain = p.catch(() => {});
          return p;
        },
      };
    },
  };
}
const env = { ROOM_REQUEST_CAP: "100000", ROOM_DAILY_CAP: "100000", IP_REPORTS_PER_HOUR: "1000", REPORT_DAILY_CAP: "100000" };
{
  const cfgPath = opt("--config", null);
  const cfg = cfgPath ? JSON.parse(fs.readFileSync(cfgPath, "utf8")) : {};
  const key = opt("--key", cfg.app_key || "");
  const spots = opt("--spots", null);
  if (key) env.APP_KEY = key;
  if (cfg.report_read_key) env.REPORT_READ_KEY = cfg.report_read_key;
  else if (args.includes("--unsigned")) env.ALLOW_UNSIGNED = "1";
  if (spots) env.DISC_SPOTS = fs.readFileSync(spots, "utf8");
  else if (cfg.disc_spots) env.DISC_SPOTS = JSON.stringify(cfg.disc_spots);
  console.log(`handshake: app key ${env.APP_KEY ? "on" : env.ALLOW_UNSIGNED ? "off (unsigned)" : "MISSING (every request 503)"}, ` +
              `disc check ${env.DISC_SPOTS ? "on" : "off"}`);
}
// ICE: the given TURN server (a local relay) or none (host candidates only); the room and IP checks run as deployed
hooks.iceServers = async () => {
  const servers = turn ? [{ urls: [turn], username: opt("--user", "hulk"), credential: opt("--pass", "hulk") }] : [];
  return new Response(JSON.stringify({ iceServers: servers, ttl: 3600, turn: !!turn, note: "local test server" }),
                      { status: 200, headers: { "Content-Type": "application/json" } });
};
env.ROOMS = namespace(Room, env);
env.QUOTA = namespace(Quota, env);
env.REPORTS = namespace(Reports, env);
// (wplay1) the play data bucket: in memory, or files under --playdata DIR (tests read the chunks back)
class Bucket {
  constructor(dir) { this.map = new Map(); this.dir = dir; }
  async put(key, value, opts = {}) {
    const bytes = Buffer.from(value.buffer ? value.buffer.slice(value.byteOffset, value.byteOffset + value.byteLength) : value);
    this.map.set(key, { bytes, customMetadata: { ...(opts.customMetadata || {}) } });
    if (this.dir) { const f = `${this.dir}/${key}`; fs.mkdirSync(f.slice(0, f.lastIndexOf("/")), { recursive: true }); fs.writeFileSync(f, bytes); }
  }
  async get(key) {
    const o = this.map.get(key);
    return o ? { key, size: o.bytes.length, customMetadata: o.customMetadata, arrayBuffer: async () => Uint8Array.from(o.bytes).buffer } : null;
  }
  async delete(key) { this.map.delete(key); }
  async list({ prefix = "", cursor, limit = 1000, include = [] } = {}) {
    const keys = [...this.map.keys()].filter((k) => k.startsWith(prefix)).sort();
    const start = cursor ? Number(cursor) : 0, page = keys.slice(start, start + limit), truncated = start + limit < keys.length;
    return { objects: page.map((k) => ({ key: k, size: this.map.get(k).bytes.length,
                                         customMetadata: include.includes("customMetadata") ? this.map.get(k).customMetadata : undefined })),
             truncated, cursor: truncated ? String(start + limit) : undefined };
  }
}
env.PLAYDATA = new Bucket(opt("--playdata", null));
env.IP_PLAYDATA_PER_HOUR = "100000";
env.PLAYDATA_DAILY_CAP = "100000";

const server = http.createServer(async (req, res) => {
  const chunks = [];
  for await (const c of req) chunks.push(c);
  const body = Buffer.concat(chunks);
  const url = `http://127.0.0.1:${port}${req.url}`;
  const headers = new Headers();
  for (const [k, v] of Object.entries(req.headers)) if (k.toLowerCase() !== "cf-connecting-ip") headers.set(k, v);
  headers.set("CF-Connecting-IP", req.socket.remoteAddress || "unknown");
  const r = await worker.fetch(new Request(url, {
    method: req.method, headers, body: ["GET", "HEAD"].includes(req.method) ? undefined : body,
  }), env);
  const out = Buffer.from(await r.arrayBuffer());
  if (log) console.log(`${new Date().toISOString()} ${req.method} ${req.url} ${r.status} ${(req.headers.authorization || "").slice(7, 13)} ${req.socket.remotePort}${r.status >= 400 ? " " + out : ""}`);
  res.writeHead(r.status, { "Content-Type": r.headers.get("Content-Type") || "application/json", "Content-Length": out.length });
  res.end(out);
});
server.listen(port, "127.0.0.1", () => console.log(`listening ${server.address().port}`));
