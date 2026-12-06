# Third-party code

The build downloads checksum-verified upstream source archives. Flux Foundry and
Portal and Jacquard headers are compiled into the extension; libuv is linked statically.
Available LICENSE files and Jacquard source documentation are installed alongside
the wheel in `pal_shell_native_licenses`.

| Dependency | Source revision | License |
| --- | --- | --- |
| [Flux Foundry](https://github.com/OtakuNathan/flux_foundry) | `eedb15cf081ad10570c7ae20da86d9d848deaf67` | MIT |
| [Portal](https://github.com/OtakuNathan/portal) | `7ae55b01a82ee6acb0fe97ef1990abd32b1d30e0` | Apache-2.0 |
| [Jacquard](https://github.com/OtakuNathan/Jacquard) | `d5296bb0dff255f929968d741efe7b69e44f3f0c` | No license declaration found in the pinned archive; upstream clarification required before release |
| [libuv](https://github.com/libuv/libuv) | `v1.50.0` | See bundled libuv LICENSE (MIT and component notices) |
| [Pal file engine](https://github.com/OtakuNathan/Pal) | Exact revision and source hashes in `pal_shell_worker/_file_core/SOURCE.json` | MIT; bundled `_file_core/LICENSE` |

Jacquard is now a checksum-pinned build dependency for the common Worker journal
state machine. Its pinned archive does not contain a LICENSE file or a licensing
declaration; the earlier MIT attribution was unsupported and has been removed.
The build includes its README as source documentation, not as a license grant.
The staged Engine domain still takes explicitly supplied roots
of this same Jacquard revision and Lease
(`f99738a73fdfef0fcd3684b6e63e746273283345`; license in its source tree).
Lease remains an opt-in staged dependency; it is not fetched implicitly.

Portal includes the Python executor GIL lifetime fix upstream. The build uses
its headers directly without a local patch. Libuv scheduling uses Flux Foundry's
bounded executor directly.

Native shell sources were extracted from Pal commit
`da16c294f143d040f3bfc064411c4244156cefeb`, Copyright (c) 2026 Nathan Wu,
under the MIT license. Pal's Python host adapter and integration tests remain
in [Pal](https://github.com/OtakuNathan/Pal/tree/main/native/shell_runtime).
