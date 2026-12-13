# Sync plugin samples

A sync plugin receives the library's changes (likes, playlist edits) in batches and sends them wherever its author
wants. The contract and the host API are in [docs/DEVELOPMENT.md](../../docs/DEVELOPMENT.md), sections 3.98 and 3.99.

## webhook-sync-sample

POSTs every batch as JSON to a webhook URL from its settings, signed with an `X-Signature` header (HMAC-SHA256, base64)
whose key `login()` creates and keeps with `host.storage.setSecret`. It shows each part of the API in about 80 lines:

- `host.storage`: a counter, the settings (`getSettings`), the signing key (`getSecret` / `setSecret` / `removeSecret`);
- `host.http.fetch`: the POST, with `Retry-After` honoured on 429 / 5xx;
- `host.webview`: `login()` shows the webhook's page in a window before it makes the key;
- `syncBatch(events)`: `acked`, `retry` (with `retry_after_ms`), `failed` and `external_id_updates`.

To try it: change `permissions.allowed_domains` in `manifest.json` to your webhook's host (webhook.site is there as an
example), zip the folder, then Ayarlar › Bağlantılar › Senkronizasyon eklentileri › Eklenti yükle. Set the URL in its
settings, sign in, turn it on and like a song: the batch arrives about 4 seconds later.

For a local server, a Debug build with `SHADETUBE_PLUGIN_ALLOW_LOCAL=1` allows plain http and this computer's addresses
(add `localhost` to `allowed_domains`).
