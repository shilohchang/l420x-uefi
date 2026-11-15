# Status

Huawei QingYun L420X (Kirin 9000C). Windows is started through the EFI tools in
this repository. Nothing in the stock firmware is changed.

## Windows (all 12 cores)

| Item | State |
|---|---|
| 12 CPU cores | works (full multi-core boot enabled via EL2 start-up patch in KirinEbsGuard3) |
| Display | works (KirinGopPinA fixes the framebuffer) |
| USB | works |
| Fn row / Fn lock, battery | not yet (embedded controller) |
| Wi-Fi, wired LAN, audio, camera, fingerprint | not yet |

No Microsoft binaries are kept in this repository.
