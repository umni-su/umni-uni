# um_sockets

UDP syslog transport for UMNI device events.

## Plain mode (token not set)

When webserver token is empty, events are sent as plain syslog:

```text
<14>umni-xxxx event: {"timestamp":...,"capability":"...","value":...}
```

No signature/auth is applied.

## Signed mode (webserver token set)

When webserver token is configured, the same token is used as HMAC key for syslog events. No separate syslog key, no legacy/dual mode.

Envelope is sent as syslog payload JSON:

```json
{
  "alg": "HS256",
  "ctx": "umni.syslog.v1",
  "data": {"timestamp":1795358803854,"capability":"ntc","serial":"...","value":22.9},
  "device": "umni-4803a0",
  "event": "ntc",
  "nonce": "16-byte-random-hex",
  "sig": "hmac-sha256-hex",
  "ts": "1795358803854",
  "v": 1
}
```

### Signing

- Algorithm: `HMAC-SHA256`.
- Key: existing webserver token.
- Signed message: canonical JSON of unsigned envelope (all fields except `sig`).
- Canonical JSON: object keys sorted lexicographically at every level, compact encoding, no insignificant whitespace.
- `ts`: Unix milliseconds as decimal string to avoid JSON integer precision loss.
- `nonce`: 16 random bytes, hex-encoded.
- `ctx`: fixed domain separation string `umni.syslog.v1`.

### Verification

1. Parse syslog packet `<PRI>host tag: payload`.
2. Parse `payload` as JSON object.
3. If token is configured for device: require signed envelope, verify `v/alg/ctx`, verify `ts` within allowed window, verify `nonce` not replayed for device within window, remove `sig`, canonicalize unsigned object, compute HMAC-SHA256, constant-time compare.
4. If token is not configured: accept plain unsigned syslog.
5. Signed envelope with configured token but invalid/missing signature, bad timestamp window, or replayed nonce must be dropped.

### Time / replay

- Receiver should enforce timestamp window (recommended ±120s).
- Receiver should keep replay cache keyed by `device + nonce` for at least 2x window.
- If device token is set and device time is unsynced (`ts` outside window), receiver should fail closed (drop event).

## Python example

See `tools/syslog_hmac_receiver.py` for a minimal UDP receiver/verifier.

### Usage

```bash
# Plain mode (token not configured on device) - accept unsigned syslog
python components/um_sockets/tools/syslog_hmac_receiver.py --port 514

# Signed mode (token configured on device) - accept only valid HMAC-signed events
python components/um_sockets/tools/syslog_hmac_receiver.py --port 514 --token <WEBSERVER_TOKEN>

# Optional hostname filter
python components/um_sockets/tools/syslog_hmac_receiver.py --port 514 --token <WEBSERVER_TOKEN> --host umni-4803a0
```

Behavior:
- `--token` omitted: accepts plain unsigned syslog events.
- `--token` set: requires signed envelope, verifies HMAC-SHA256, timestamp window (±120s), and nonce replay; unsigned or invalid events are dropped.
- Output lines are `OK ...` for accepted events and `DROP ...` for rejected ones.
