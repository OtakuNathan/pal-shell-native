# Third-party code

The build downloads checksum-verified upstream source archives. Flux Foundry,
Portal, Jacquard and Lease headers are compiled into the native images; libuv is linked statically.
Available LICENSE files and Jacquard source documentation are installed alongside
the wheel in `pal_shell_native_licenses`.

| Dependency | Source revision | License |
| --- | --- | --- |
| [Flux Foundry](https://github.com/OtakuNathan/flux_foundry) | `eedb15cf081ad10570c7ae20da86d9d848deaf67` | MIT |
| [Portal](https://github.com/OtakuNathan/portal) | `7ae55b01a82ee6acb0fe97ef1990abd32b1d30e0` | Apache-2.0 |
| [Jacquard](https://github.com/OtakuNathan/Jacquard) | `d5296bb0dff255f929968d741efe7b69e44f3f0c` | No license declaration found in the pinned archive; upstream clarification required before release |
| [Lease](https://github.com/OtakuNathan/lease) | `f99738a73fdfef0fcd3684b6e63e746273283345` | MIT; bundled `lease-LICENSE` in the native profile |
| [libuv](https://github.com/libuv/libuv) | `v1.50.0` | See bundled libuv LICENSE (MIT and component notices) |
| OpenSSL crypto provider | Build-platform OpenSSL (reported by CMake); dynamically linked | Apache-2.0 for OpenSSL 3; preserve provider notices when repairing/bundling release wheels |
| [Pal file engine](https://github.com/OtakuNathan/Pal) | Exact revision and source hashes in `pal_shell_worker/_file_core/SOURCE.json` | MIT; bundled `_file_core/LICENSE` |

Jacquard is now a checksum-pinned build dependency for the common Worker journal
state machine. Its pinned archive does not contain a LICENSE file or a licensing
declaration; the earlier MIT attribution was unsupported and has been removed.
The build includes its README as source documentation, not as a license grant.
The default Engine profile uses this same Jacquard revision and Lease.
Both archives are checksum pinned. Exact local source roots may be supplied for
offline builds; Worker and Engine resolve the same Jacquard root. The explicit
fresh legacy oracle profile defaults the Engine domain off and does not fetch or
compile Lease.

Native domain conformance tests use nlohmann/json 3.11.3 (MIT), from an exact
system package or its checksum-pinned upstream archive. This test-only codec is
not compiled into the shipped native images.

Portal includes the Python executor GIL lifetime fix upstream. The build uses
its headers directly without a local patch. Libuv scheduling uses Flux Foundry's
bounded executor directly.

Native shell sources were extracted from Pal commit
`da16c294f143d040f3bfc064411c4244156cefeb`, Copyright (c) 2026 Nathan Wu,
under the MIT license. Pal's Python host adapter and integration tests remain
in [Pal](https://github.com/OtakuNathan/Pal/tree/main/native/shell_runtime).
