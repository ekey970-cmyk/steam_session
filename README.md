# steam_session

C++23 Steam session library: login, web session/cookies, inventory, Community Market sell/buy, trade offers (send + accept via `trade_with`), TF2 GC helpers.

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Produces static library `steam_session` (`libsteam_session.a`) and optional test binaries under `bin/` (configured in `CMakeLists.txt`).

## Dependencies

- C++23 compiler
- OpenSSL
- libcurl
- zlib

## Main API

`SteamSession` (`session/steam_session.h`):

- Auth: `from_fields` / `from_csv_line`, `sign_in`, `ensure_signed_in`
- Inventory / wallet: `fetch_inventory`, `fetch_wallet`
- Market: `sell_item`, `sell_marketable_by_buy_orders`, `buy_item_at_ask`, `remove_market_listing`
- Trades: `send_trade_offer`, `trade_with`, `fetch_trade_offer_url`
- Orchestration: `authorize`, `acquire_work`, `distribute_sell_by_buy_orders` (`session/work_lease.h`)

CSV account format: `login,password,shared_secret,identity_secret[,email,email_pass,revocation,steam_id]`

Do not commit real accounts or proxies.
