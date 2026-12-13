// Webhook sync: the sample sync plugin (docs/DEVELOPMENT.md 3.99, examples/plugins/README.md). Each batch of library
// events is POSTed as JSON to the webhook URL from the settings and signed with an HMAC key that login() creates.
// It uses host.storage, host.http.fetch, host.webview and syncBatch; nothing in it is specific to a music service.

const MAX_RETRY_MS = 10 * 60 * 1000;

function settings() {
  const s = host.storage.getSettings();
  return { url: String(s.url || ""), label: String(s.label || ""), idsOnly: s.batch_note === "ids-only" };
}

const hostOf = (url) => url.replace(/^[a-z]+:\/\//i, "").split(/[/?#]/)[0];
const retryAll = (events, reason, ms) => ({ retry: events.map((e) => ({ id: e.event_id, reason, retry_after_ms: ms })) });

export default {
  init() {
    const loads = (host.storage.get("loads") || 0) + 1;
    host.storage.set("loads", loads);
    host.log("info", `webhook-sync loaded (${loads})`);
  },

  getStatus() {
    const { url, label } = settings();
    if (!host.storage.getSecret("signing_key")) return { authenticated: false, message: "Sign in to create a signing key" };
    return { authenticated: true, accountLabel: label || hostOf(url) };
  },

  // Shows the webhook's page in a window (close it when done), then makes the key that signs every batch.
  async login() {
    const { url } = settings();
    if (host.webview) {
      try {
        const r = await host.webview.open({ url, visible: true, timeout_ms: 5 * 60 * 1000 });
        host.log("info", `sign-in window closed (${r.closedBy})`);
      } catch (e) {
        host.log("warn", `no sign-in window: ${e.code || e.message}`);
      }
    }
    host.storage.setSecret("signing_key", host.crypto.randomUUID());
  },

  logout() {
    host.storage.removeSecret("signing_key");
  },

  async syncBatch(events) {
    const { url, idsOnly } = settings();
    const key = host.storage.getSecret("signing_key");
    if (!key) return retryAll(events, "not signed in", 60 * 1000);
    const sent = idsOnly ? events.map(({ event_id, type, timestamp_ms }) => ({ event_id, type, timestamp_ms })) : events;
    const body = JSON.stringify({ source: "shadetube", sent_at: Date.now(), events: sent });
    let res;
    try {
      res = await host.http.fetch({
        url, method: "POST", body, timeout_ms: 20 * 1000,
        headers: { "Content-Type": "application/json", "X-Signature": host.crypto.hmacSha256Base64(key, body) },
      });
    } catch (e) {
      return retryAll(events, `network: ${e.message}`, 30 * 1000);   // no answer: the same events again later
    }
    const ids = events.map((e) => e.event_id);
    if (res.ok) {
      host.storage.set("last_sent_ms", Date.now());
      // A webhook may answer {"ids": [{"entity", "local_id", "external_id"}]}: kept for later batches.
      let answer = {};
      try { answer = res.json() || {}; } catch (e) { /* not JSON: nothing to keep */ }
      const updates = (Array.isArray(answer.ids) ? answer.ids : []).map((x) => ({
        entity: x.entity, local_id: x.local_id, provider: "webhook", external_id: String(x.external_id || ""),
      }));
      return { acked: ids, external_id_updates: updates };
    }
    if (res.status === 429 || res.status >= 500) {
      const after = Math.min((Number(res.headers["retry-after"]) || 30) * 1000, MAX_RETRY_MS);
      return retryAll(events, `HTTP ${res.status}`, after);
    }
    return { failed: ids.map((id) => ({ id, reason: `HTTP ${res.status}: ${res.text().slice(0, 200)}` })) };
  },
};
