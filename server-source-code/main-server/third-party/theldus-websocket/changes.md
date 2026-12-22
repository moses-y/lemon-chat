# Changes to wsServer in Lemon Chat

Updated 2026-12-20. This directory contains Lemon Chat's modified copy of wsServer by Davidson Francis and contributors. The original source notices and license are retained. The Base64, SHA-1 and UTF-8 files carry their own attribution notices. [Upstream project](https://github.com/Theldus/wsServer) · [Bundled license](LICENSE)

## Package version 1.0

The [Makefile imported with Lemon Chat](https://github.com/azc5OQ/lemon-chat/blob/92f3e2b65c69fec430f16e5d9fb39a11bcfce90e/server-source-code/theldus-websocket/Makefile#L143) wrote `Version: 1.0` to `wsserver.pc`. The [upstream Makefile](https://github.com/Theldus/wsServer/blob/master/Makefile) declares the same version. The server build reports this package version and marks the source as modified. The exact upstream commit remains unknown.

## Comparison revisions

The file comparison uses upstream master at [ada96847](https://github.com/Theldus/wsServer/tree/ada968473fca66b6ac3935589056609dfaf23786), dated 2026-07-26. Lemon Chat's earliest recorded copy, [92f3e2b6](https://github.com/azc5OQ/lemon-chat/commit/92f3e2b6), was imported on 2025-10-28 with changes already present. The original fork commit is unconfirmed. The README in that copy matches the older [7e90ec95 upstream tree](https://github.com/Theldus/wsServer/tree/7e90ec9528deb89972a842722975e2bbba856600). Later upstream changes, including its numeric client handles, account for some differences seen today.

## Transport and public API

| Area | Lemon Chat behavior |
| ---- | ------------------- |
| Connections and callbacks | The server passes connection pointers to callbacks and send functions. Its listener takes events, port, thread mode and timeout separately. Current upstream takes a server configuration structure and uses numeric client handles. The fork uses an IPv4 listener, allocates a fixed-address table at startup from the requested capacity, exposes its slot size, and adjusts the listen backlog. |
| HTTP upgrade | Reads fragmented request headers with a size limit and deadline. Preserves frame bytes that arrive in the same read as the end of the headers. Checks the HTTP/1.1 GET request, Host, version 13, Upgrade and Connection tokens, and a canonical Base64 client key before producing the response. |
| Proxied addresses | Keeps the socket peer address and a separate forwarded address. For a loopback connection it can read the configured stunnel or Tailscale Funnel header. It checks address syntax and rejects malformed or duplicate values. The application selects the mode. |
| Incoming messages | Tracks the bytes reserved for incoming messages across connections. Supports a smaller pre-login limit and an application-set per-connection limit. Enforces whole-message and progress deadlines, masking, frame size and fragmentation rules. Checks close codes, close reason text and UTF-8 text across fragments. |
| Outgoing chat | Adds bounded queues per connection and across the server. Encoding workers prepare frames separately from socket writes. Each socket has one assigned writer for partial writes and stall detection. Queue APIs distinguish ordinary messages, bulk traffic that can be refused, and keepalives with reserved capacity. Release callbacks handle encoded data and cancelled jobs. |
| Voice, music and video | Recognizes the audio and video request paths and binds the connection to a Lemon Chat client. Dedicated writers use bounded ring buffers. Voice, music and video have different stale-frame limits. The application can clear pending media. Media sockets use their own frame limits, send timeouts and connection checks. |
| Socket lifetime and diagnostics | Coordinates shutdown with connection readers and queue writers, records the first close reason, supports closing with an explicit code and exposes sent and received byte counters. Includes Windows socket polling and backlog handling, and macOS socket and feature-macro changes. |

## Other bundled files

| Files | Difference from the upstream comparison revision |
| - | - |
| `ws.c`, `ws.h` | Implement and expose the transport changes above. They also contain local debug switches, constants and formatting. |
| `handshake.c` | Contains the request and forwarded-address parsing described above, changes to response allocation and cleanup, and platform-specific address headers. |
| `base64.c`, `base64.h` | Encoding and decoding return buffers owned by the server memory manager. The size calculation includes line breaks and the terminator. The implementation uses the local header path. Formatting and declaration layout also differ. |
| `sha1.c`, `sha1.h` | Lengths, status values and loop indices use the server integer types. Hash words and digest bytes retain the widths SHA-1 requires. |
| `utf8.c`, `utf8.h` | The validator takes 64-bit lengths. Its byte table and 32-bit decoding state retain their original widths. |
| Build, documentation and license | Lemon Chat compiles the five C files directly into the server and lists their five headers in its main CMake file. UTF-8 validation stays enabled. The upstream example programs, build targets, ToyWS client, manuals and test suite are outside this source bundle. The bundled README came from an older upstream layout. The license text matches the comparison revision. [Server build](../../main/CMakeLists.txt) |

## Recorded history

These dates refer to changes recorded in Lemon Chat's Git history.

| Date | Change |
| ---- | ------ |
| 2025-10-28 | First recorded import of the modified sources. [92f3e2b6](https://github.com/azc5OQ/lemon-chat/commit/92f3e2b6) |
| 2026-06-28 and 2026-08-10 | Added stunnel client-address handling. Later changed ping-timeout shutdown so the connection reader performs normal teardown. [f93e6d8e](https://github.com/azc5OQ/lemon-chat/commit/f93e6d8e) · [dc15d5b1](https://github.com/azc5OQ/lemon-chat/commit/dc15d5b1) |
| 2026-09-22 | Added runtime allocation of connection slots. [e2b19030](https://github.com/azc5OQ/lemon-chat/commit/e2b19030) |
| 2026-10-12 through 2026-10-27 | Added media connection binding, chat socket writers, queued keepalives and selectable forwarded-address handling. [172e9b11](https://github.com/azc5OQ/lemon-chat/commit/172e9b11) · [6fc70160](https://github.com/azc5OQ/lemon-chat/commit/6fc70160) · [8eb32787](https://github.com/azc5OQ/lemon-chat/commit/8eb32787) · [bff60949](https://github.com/azc5OQ/lemon-chat/commit/bff60949) |
| 2026-11-04 through 2026-11-09 | Updated macOS support, retained the first close reason, tightened handshake validation and bounded incoming allocations. [cc4ade1a](https://github.com/azc5OQ/lemon-chat/commit/cc4ade1a) · [7d126089](https://github.com/azc5OQ/lemon-chat/commit/7d126089) · [20b5f98b](https://github.com/azc5OQ/lemon-chat/commit/20b5f98b) |
| 2026-12-04 | Moved the maintained sources from third-party into main. Removed the redundant archive build from the platform scripts, removed the standalone CMake project and incorporated the sources and headers into the server target. Placed all nine files in this directory using sibling header includes. Removed the fork-local .gitignore and .travis.yml. |
| 2026-12-12 | Moved the maintained folder back to `third-party/theldus-websocket`. Updated the server include, the transport includes, the CMake source list and the `VALIDATE_UTF8` source property. Updated the build link and the comparison command. The server still compiles all five sources directly. |

### Debug calls on 2026-12-15

In `ws.c`, 24 single debug calls now share a line with their debug macro. The conditions, arguments and messages are unchanged.

### Socket calls on 2026-12-13

During the handshake, `LOCAL_DEFINE__SOCKET_INPUT` controls receive timeouts and chat startup. File input still skips these calls. The reader now uses `RUNTIME_WINDOWS` for the cancellation check after `WSAPoll`. The shutdown call uses the platform's existing constant through `LOCAL_DEFINE__SHUTDOWN_BOTH`.

### Frame reader and handshake on 2026-12-12

* In `ws.c`, data and control frames share one read call. The reader tracks the assembled length in the frame and uses a separate control payload. It unmasks four bytes per word with fixed size copies that work on unaligned addresses. The repeated mask preserves its position across socket reads. A byte loop handles the last one to three bytes.
* The frame owns the assembled chat message and its reservation. One cleanup function releases both after delivery, on a read error or when a close interrupts a message. Media connections reuse their own buffers and skip the shared counter update when they have no reservation.
* Removed the unused `skip_frame` function, its warning suppression, the unused bit shift, duplicate byte counters and the separate masks for each frame type. Simplified the checks for fragments, control frames and text encoding. Updated the related debug messages and comments.
* Made the chat byte limit local to the queue check. Moved the poll interval to the other timeout definitions and removed redundant local qualifiers from the connection reset and accept loop.
* In `utf8.c`, the validators track the decoder state without building unused code points. They handle ASCII directly, stop on rejection and carry incomplete sequences across fragments. Both length based checks share one loop.
* In `base64.h` and `handshake.c`, the handshake uses the existing read only Base64 table. The header parser checks the key length before copying. The accept function checks its alphabet and padding once. Removed the second alphabet and moved the parser locals to the start of their functions.

### Chat scheduling on 2026-12-12

* In `ws.c`, encoder threads take the next connection from a FIFO list under `chat_mutex`. They previously scanned every connection and rotated the connection list. Each connection can wait in the FIFO once. A keepalive can take priority before encoding starts. Stopping a queue removes it from the FIFO.
* The socket writer tracks connections with queued messages or a pending close deadline. It skips idle connections. Finishing the last message or disconnecting unlinks a queue without scanning other connections. The list links are part of each queue.
* Encoding, polling and socket writes run outside the shared mutex. The writer still checks active queues under that mutex and writes up to 16 KiB per ready socket per pass.

### WebSocket definitions on 2026-12-12

* Grouped private buffer sizes, queue limits and timers in `ws.c` by purpose. Private macros use `LOCAL_DEFINE__`. Frame codes, close codes and connection states use enums. The existing `MAX_CLIENTS`, `WS_HANDSHAKE_TIMEOUT_MS`, `WS_CHAT_TOTAL_BYTES` and `WS_CHAT_STALL_TIMEOUT_MS` build options still override their defaults.
* Replaced the client check, fatal error and socket I/O macros with typed helpers. The I/O helpers retain the `AFL_FUZZ` paths. Diagnostics use one optional trace macro. The close timer converts its single delay directly.
* Initialized local scalars and pointers explicitly in `ws.c`, `handshake.c`, `sha1.c` and `base64.c`. Moved lookups, allocation, clock and receive calls out of declarations. The reader still clears its full frame state on connection. The writer and media queue fill only the scratch bytes they consume. Split the media expiry selection into separate cases. The queue capacities, timeout values and frame format are unchanged.
* Grouped the shared definitions in `ws.h` without changing their public names. In `handshake.c`, grouped the key and response definitions, used the key header directly and derived the GUID length from its string. In `sha1.c`, a typed rotate function evaluates each argument once.

### Source layout and diagnostics on 2026-12-12

* Placed file descriptions after includes and marked the local definitions, structures and static declarations. Moved static function implementations after the public functions. Kept platform selectors and the upstream copyright notices.
* Used the server debug guard for transport diagnostics. The existing `DEBUG_THELDUS_WEBSOCKET` compiler option enables `DBG_THELDUS_WEBSOCKET`. Handshake messages report the result without printing the request, response or client address.
* Initialized remaining local variables before evaluating their expressions. The transport still fills large scratch areas only as needed.

* Named the remaining private helpers in `ws.c` and `handshake.c` using the server convention. Updated function descriptions and typed parameter spacing. Public entry points retain their names.

### Verification on 2026-12-12

* A Linux loopback test connected 1,000 chat sockets to the transport with an echo callback. All 4,000 mixed replies arrived. With one reader stalled, the other 999 received all 3,996 replies. Ordered bursts with priority messages returned 10,989 frames. Another 80 connections were replaced while messages were pending. Audio and video were checked separately.
* With all three WebSockets open, each user has three reader threads and two media writers. At 1,000 users that is about 5,000 connection threads plus the shared workers. The chat test did not simulate that workload or server broadcasts.
* The isolated Linux frame reader benchmark used the median of seven runs per version. A 160 byte binary frame went from 307 to 160 ns. A 16 KiB binary frame went from 15.11 to 3.05 microseconds. These timings exclude the network and application callbacks.
* The UTF-8 comparison matched the previous decoder for all 2,304 state transitions and all 65,536 pairs of bytes. The socket test also checked fragmented text, control frames and payloads spanning multiple reads.
* Windows linked using Zig and local compatibility objects. Linux linked using GCC and existing Linux dependencies. All five sources compiled for macOS ARM64. The full macOS server link remains unverified.
* The separate queue and socket stall tests still refer to the former directory. Their files were left unchanged.

### Shared type definitions on 2026-12-12

The transport headers read their integer typedefs from the server's `definitions.h`. They can still be included on their own.

### Integer types on 2026-12-11

The transport uses the server aliases for 8-, 16- and 32-bit integers. POSIX socket descriptors use `int32`, which is an alias for C `int`. The wire format and callback signatures keep their original widths.

### Integer widths and memory ownership on 2026-12-04

The transport uses the server's `int64` and `uint64` types for lengths, indices and status values. POSIX descriptors use `int` and Windows sockets use `SOCKET`. Socket options and address lengths retain the platform types. The server and transport now share the same 64-bit message and encoder callback signatures. Protocol fields and SHA-1 words retain their encoded widths using the server aliases. The byte counters use `_Atomic(uint64)`. Internal predicates and flags in the transport and handshake use `boole`, `TRUE` and `FALSE`. Function comments list parameter types, return values and ownership or locking requirements where applicable. Implementation comments use the server style. Each C file declares its static functions before their definitions. Project macros precede the includes, and socket fallbacks follow the native headers. File scope variables use external linkage.

The server memory manager owns transport buffers and clears them on release. Outgoing encoders still supply their own release functions. Incoming fragments reuse reserved space, and the receive budget covers both buffers while a message grows. The handshake hashes the key and GUID directly. The reader clears its frame state when the connection starts, unmasks incoming payloads in chunks and wipes the full receive and control buffers on disconnect. The media writer wipes its outgoing frame buffer on exit. Connection cleanup resets both atomic values and wipes the rest of the WebSocket connection struct after its locks are destroyed. The socket handle stays invalid until the slot is reused. Copied chat frames keep their payload in the same allocation as the queue entry. The Base64 decoder shares a read-only lookup table. Private framing and handshake macros live in their respective C files.

On 2026-12-12 the file description moved to the first line of all five C files and the four existing headers. Original copyright and license notices remain intact. In ws.c the receive budget loop condition now occupies its own line. The atomic operation and limits are unchanged.

The same day, the C files placed includes ahead of local limits and tables. Required platform feature switches still precede the system headers. The original source notices follow the includes. A file globals section groups the socket settings, queue state, worker variables and lookup tables in their respective files. Linkage, values and limits are unchanged.

On 2026-12-12 ws.c and handshake.c began including the private ws_platform.h first. It selects the system interfaces before the socket headers and keeps Winsock ahead of windows.h. Both files now use the Darwin interfaces on macOS. Their local constants follow all includes. The main CMake file lists the new header.

### 2026-12-20

* A client reached 1,024 queued messages with about 3 MiB waiting. The old message count disconnected it even though its byte budget had room. `ws.c` now counts each job header and its reserved bytes. The fixed client and server message counts are gone. Disconnects identify which byte budget was exhausted.
* `ws_set_chat_queue_budget` in `ws.h` and `ws.c` sizes the queue at startup. Leave `outgoing_queue_mib` absent or set it to `0` in `server_settings.json` for one eighth of available memory. For example, 256 MiB available gives 32 MiB for outgoing messages. With 128 GiB available the budget is 16 GiB. Memory is allocated as messages arrive.
* A positive value selects a budget in MiB after a restart. The build option `WS_CHAT_TOTAL_BYTES` takes precedence. Automatic sizing uses Windows memory and commit availability, Linux MemAvailable with the visible cgroup v2 memory limit, or free and inactive pages on macOS. Its minimum is 1 MiB and it uses at most a quarter of the address space. If detection fails it uses 64 MiB.
* A client can use one eighth of the budget, with at least 16 MiB when the total permits. Controls and channel keys can use the last 1/64 of either budget. Busy attachment queues return a retry result.
* Removed the 200 ms rejection and the typing shortcut. When a broadcast would exceed roughly two seconds of deliveries or half the outgoing byte budget, `ws_chat_begin_request` queues it once. Later ordinary requests from that sender wait in order. The dispatcher takes one turn per waiting sender and checks the original connection before processing a request. The estimate still uses open connections. Recipient counts are diagnostic only.
* Deferred requests have a separate allowance equal to one quarter of the outgoing budget. A single larger request can use an empty queue. When the allowance is full, the reader waits without holding a server lock. Disconnect cleanup waits for an active handler and clears pending requests before reusing the socket slot. The original receipt time is used for action limits.
* Keepalives, media setup and key distribution can proceed while broadcasts wait. `ws_queue_ordered_text` lets controls go first and lets channel keys pass chat payloads after the latest membership or other ordered update. Neither interrupts a frame being encoded or sent. Both can use reserved space.
* Socket writers split connections by slot. Each writer owns a list of active sockets and its polling buffers. A connection stays with one writer through partial writes. The server starts one writer per two logical CPUs, rounded down, with at least one and at most one per socket slot. Broadcast pacing uses the combined delivery rate.
* Lemon Chat reserves the metadata context, any private text copy and the padded encrypted envelope for each delivery. Recipients share the original text until the last reference is released. Each connection still encrypts its own copy.

## Reviewing the exact source differences

From the Lemon Chat repository root, with an upstream checkout alongside it, these commands show every changed line in the bundled C files and headers, including formatting. Git returns status 1 when it finds differences.

```sh
git -C ../wsServer checkout --detach ada968473fca66b6ac3935589056609dfaf23786
for original in ../wsServer/src/*.c ../wsServer/include/*.h
do
    git diff --no-index -- "$original" "server-source-code/main-server/third-party/theldus-websocket/$(basename "$original")"
    case $? in 0|1) ;; *) exit 2 ;; esac
done
```
