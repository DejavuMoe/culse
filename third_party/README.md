# Third-Party Dependencies

## Vendored Single-File C Libraries

| Library | Version | License | Source | SHA-256 |
|---|---|---|---|---|
| `yyjson` | `0.13.0` | MIT | `https://github.com/ibireme/yyjson/tree/0.13.0` | `yyjson.h`: `EF803CDA5C06B8962FACE6DFA39C3284B3BCF3E73F4D7317664690CC779679CA`<br>`yyjson.c`: `D2D58EF0A3B2267862DC363832C4F3185FD375AEA933D5D3419D1A940D6ECE2E` |
| `Monocypher` | `4.0.3` | CC0-1.0 / BSD-2-Clause | `https://github.com/LoupVaillant/Monocypher/tree/4.0.3` | `monocypher.h`: `FCAF6ED771358BB4F40FBA016F6518AE86EC02B1B877D2CC35AD92D3A26FD7B3`<br>`monocypher.c`: `F1F838CDD483BDEBE0DF0FF5C5ED60535E496F769C6A2F933AC4C0B114207123` |

## System / Alpine Static Build Libraries

Used via `pkg-config` in dev builds and linked statically (`-static`) in `packaging/Dockerfile.alpine-build` (Alpine 3.25 musl):

- `sqlite3` (Public Domain) — Hub only (`sqlite-dev` / `sqlite-static`)
- `mbedTLS 4.x (PSA)` (Apache-2.0) — Outbound TLS for Agent WSS and Hub Telegram/Webhook (`mbedtls-dev` / `mbedtls-static`)
- `libmaxminddb` (Apache-2.0) — Optional Hub local `.mmdb` GeoIP lookup (`libmaxminddb-dev` / `libmaxminddb-static`)
