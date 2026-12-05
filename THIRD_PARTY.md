# Third-party code

The build downloads checksum-verified upstream source archives. Flux Foundry and
Portal headers are compiled into the extension; libuv is linked statically.
Their LICENSE files are installed alongside the wheel in `pal_shell_native_licenses`.

| Dependency | Source revision | License |
| --- | --- | --- |
| [Flux Foundry](https://github.com/OtakuNathan/flux_foundry) | `eedb15cf081ad10570c7ae20da86d9d848deaf67` | MIT |
| [Portal](https://github.com/OtakuNathan/portal) | `7ae55b01a82ee6acb0fe97ef1990abd32b1d30e0` | Apache-2.0 |
| [libuv](https://github.com/libuv/libuv) | `v1.50.0` | See bundled libuv LICENSE (MIT and component notices) |
| [Pal file engine](https://github.com/OtakuNathan/Pal) | Exact revision and source hashes in `pal_shell_worker/_file_core/SOURCE.json` | MIT; bundled `_file_core/LICENSE` |

The staged native domain uses local, exact source trees of Jacquard
(`d5296bb0dff255f929968d741efe7b69e44f3f0c`, MIT) and Lease
(`f99738a73fdfef0fcd3684b6e63e746273283345`; license in its source tree).
These revisions are not fetched implicitly: the domain profile refuses to
configure without both explicitly supplied roots. Neither is included in the
current released wheel. The pure clock uses Jacquard; it does not need a
borrow or Lease allocation.

Portal includes the Python executor GIL lifetime fix upstream. The build uses
its headers directly without a local patch. Libuv scheduling uses Flux Foundry's
bounded executor directly.

Native shell sources were extracted from Pal commit
`da16c294f143d040f3bfc064411c4244156cefeb`, Copyright (c) 2026 Nathan Wu,
under the MIT license. Pal's Python host adapter and integration tests remain
in [Pal](https://github.com/OtakuNathan/Pal/tree/main/native/shell_runtime).
