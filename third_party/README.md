# Third-Party Dependencies

## Vendored Single-File C Libraries

| Library | Version | License | Source | SHA-256 |
|---|---|---|---|---|
| `yyjson` | `0.10.0` | MIT | `https://github.com/ibireme/yyjson/tree/0.10.0` | `yyjson.h`: `ADCE02AEF5DFD868F7C0B632BD23BC0E79FA710B70D93BFE334C2BD15B21A41D`<br>`yyjson.c`: `98489C068AB65298320710E5BE4C1090AF1B5676E41301A3525B2E732641AACE` |
| `Monocypher` | `4.0.2` | CC0-1.0 / BSD-2-Clause | `https://github.com/LoupVaillant/Monocypher/tree/4.0.2` | `monocypher.h`: `FCAF6ED771358BB4F40FBA016F6518AE86EC02B1B877D2CC35AD92D3A26FD7B3`<br>`monocypher.c`: `02174117935699D418443C75A558A287DEB06EF8CF7C1ADCED61D9047D2F323D` |

## System / Alpine Static Build Libraries

Used via `pkg-config` in dev builds and linked statically (`-static`) in `packaging/Dockerfile.alpine-build` (Alpine 3.21 musl):

- `sqlite3` (Public Domain) — Hub only (`sqlite-dev` / `sqlite-static`)
- `mbedTLS 3.x` (Apache-2.0) — Outbound TLS for Agent WSS and Hub Telegram/Webhook (`mbedtls-dev` / `mbedtls-static`)
- `libmaxminddb` (Apache-2.0) — Optional Hub local `.mmdb` GeoIP lookup (`libmaxminddb-dev` / `libmaxminddb-static`)
