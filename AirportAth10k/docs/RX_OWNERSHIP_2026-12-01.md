# HTT explicit-PADDR RX buffer ownership review

Date: 2026-12-01

## Scope

This change is limited to the production Sequoia HAL under
`refport/itlwm/itlwm/hal_ath10k/`. It addresses only the ownership boundary for
the fixed 1023-buffer, 2048-byte HTT RX pool when firmware emits explicit PADDR
indications (HTT type `0x12`).

It does not claim to complete RX fragment chaining, A-MSDU assembly, a bounded
replenishment worker, WPA2 association, or bidirectional data traffic.

## Reference contract

Linux ath10k's explicit-PADDR path resolves each returned DMA address against
the live RX-buffer lookup, removes the buffer from that lookup, decreases the
ring fill count, and does not immediately reuse the buffer while RX processing
may still reference it. The refill path runs separately and refills in bounded
batches toward the configured ring fill level:

- `htt_rx_pop_paddr()` and the PADDR lookup/removal path:
  https://codebrowser.dev/linux/linux/drivers/net/wireless/ath/ath10k/htt_rx.c.html
- RX processing comments and deferred refill rationale:
  https://codebrowser.dev/linux/linux/drivers/net/wireless/ath/ath10k/htt_rx.c.html#L458
- Refill task and bounded target fill:
  https://codebrowser.dev/linux/linux/drivers/net/wireless/ath/ath10k/htt_rx.c.html#L226

This is stricter than merely checking whether an address falls inside the DMA
pool. An in-range address can still be stale, repeated, or already held by the
host.

## Changes

1. Added `Ath10kRxOwnership.hpp`. The pool starts host-owned before the RX ring
   is configured. Only after `HTT RX_RING_CFG` submission succeeds is the full
   pool marked firmware-owned.
2. `serviceHttRxPaddr()` validates the complete PADDR list before changing
   state. It rejects invalid addresses, IDs already held by the host, and
   duplicate IDs within one indication as one transaction; it does not accept
   only a prefix of a malformed batch.
3. The PADDR indication path synchronizes the RX pool once for the complete
   batch; the retry path synchronizes once per retry pass. `serviceOneRxPaddr()`
   requires the ID to be host-owned and checks the descriptor DONE bit. If DONE
   is not visible, the buffer remains host-owned and is not delivered/reposted.
4. After the complete PADDR list has been accepted, the pool is synchronized
   once for the entire indication batch; individual buffers then share that
   synchronized snapshot. A failed pool sync leaves the whole batch host-owned.
5. Buffers that are not DONE yet, or whose batch pool sync failed, enter a
   fixed-capacity FIFO retry queue. The queue deduplicates IDs and is retried
   from subsequent WMI pump passes under the same serialized pump owner. A ring
   reset clears pending IDs only when the new RX_RING_CFG has been accepted.
6. The opt-in recycle path appends the address, synchronizes the ring, updates
   and synchronizes the index, and only then transfers ownership back to
   firmware. The PADDR path no longer advances the in-order RX read index.
7. Added ioreg counters for firmware-owned buffers, host-owned buffers,
   ownership errors, not-DONE indications, PADDR pool-sync failures, pending
   depth/high-water/retries/drops, successful reposts, and repost failures.

## Tests and validation

- Added `tests/test_rx_ownership.cpp` to the repository's host test target.
  Coverage includes initial ownership, full-ring posting, batch transfer,
  duplicate/stale/out-of-range rejection without partial mutation, repost
  validation, ring reset, and the pending queue's FIFO/wrap/duplicate/capacity
  behavior.
- Independently compiled and ran a standalone C++17 state-transition harness
  with Clang, `-Wall -Wextra -Werror`, AddressSanitizer, and
  UndefinedBehaviorSanitizer. The assertions passed.
- The complete repository `make tests`, `make check`, Sequoia Xcode build,
  `make check-refs`, and real-device RX tests have not been run in this
  execution environment.

## Safety boundary and known limitations

- `ath10k_rx_recycle` remains disabled by default. This patch does not enable
  it or authorize an EFI deployment.
- A PADDR buffer whose DONE bit is still clear remains host-owned and queued
  for retry by a subsequent WMI pump. If the WMI pump exits or no later pump is
  scheduled, the buffer remains host-owned and is not delivered/reposted; this
  intentionally fails closed rather than returning DMA memory while firmware
  completion is uncertain. Queue overflow is counted and also leaves the
  buffer host-owned.
- The current experimental recycle path is still a per-buffer append, not the
  Linux-style bounded batch refill worker. It must not be considered validated
  for sustained traffic.
- PADDR fragment/chained-buffer semantics and end-to-end A-MSDU delivery still
  require separate work and tests.
- No association, WPA2 handshake, DHCP, or sustained RX/TX success is claimed.

## Next engineering gate

Before enabling recycling for a real-device test, replace the remaining
per-buffer append experiment with a low-watermark, bounded batch refill worker,
validate PADDR fragment ownership, and prove the queue behavior under reentrant
EAPOL/key installation. Then run the repository's full host checks and the
Sequoia production build on the Mac development machine before any controlled
USB-EFI test.

## Bounded refill implementation design (2026-12-02)

A source review of the current `serviceOneRxPaddr()` confirms that the opt-in
recycle path still performs one ring DMA sync and one index DMA sync per
buffer. It also writes the ring entry before the index update, which is the
right publication order for a single buffer but does not provide an efficient
or easily auditable batch transaction. Do not enable this path.

The next implementation should split RX buffer handling into three distinct
states/queues:

1. **Returned / awaiting DONE**: the existing `RXPendingQueue` continues to
   hold IDs whose descriptor DONE bit was not visible or whose pool sync
   failed. These IDs remain host-owned and must never be placed in the refill
   queue until DONE and CPU-side processing have completed.
2. **Processed / awaiting refill**: after the complete CPU-side frame read and
   all synchronous delivery/defer-copy work has finished, enqueue the ID in a
   second fixed-capacity FIFO. Enqueueing does not change ownership.
3. **Firmware-owned**: only after a complete refill batch has been published
   successfully may ownership transition back to firmware.

The refill worker must run only under the existing serialized WMI pump owner;
it must not create a second thread or perform DMA work from a net80211 callback.
Each invocation is bounded (initial target: at most 32 buffers) and uses this
transaction:

- Select up to the batch limit from the processed FIFO without removing them.
- Verify every ID is in range, host-owned, unique in the batch, and that the
  target ring slots are available. Do not partially publish malformed batches.
- Write all DMA addresses into consecutive ring slots in producer order.
- Synchronize the ring exactly once. On failure, leave the FIFO and ownership
  unchanged.
- Write the new producer index and synchronize the index exactly once. On
  failure, leave ownership host-side and do not advance the software producer
  index; the ring contents may be rewritten on retry because the firmware was
  not notified by a successfully synchronized index.
- Only after both DMA sync operations succeed, commit the FIFO removal,
  transition every ID to firmware-owned, and advance the software producer
  index as one logical commit.
- Keep the feature disabled until the above transaction is covered by tests
  and real-device validation. If the DMA API cannot guarantee that a failed
  index sync means the device cannot observe the new index, the implementation
  must use a stronger rollback/quiesce protocol rather than assuming retry is
  safe.

Required host tests: bounded batch size; FIFO order and wrap; duplicate and
out-of-range rejection; all-or-nothing ownership changes; ring-sync failure;
index-sync failure; retry after either failure; ring wrap; queue capacity;
reset while pending; and reentrant enqueue attempts being rejected or safely
serialized. Add a fake DMA publisher so the tests can assert exactly one ring
sync and one index sync per successful batch and zero ownership transfers on
failure.

Required target validation before enabling recycle: full `make check`,
`make check-refs`, Sequoia Xcode Release/x86_64 build, then controlled USB-EFI
testing with the feature still off by default. Only after confirming PADDR
fragment/chained-buffer semantics and EAPOL/key-install reentrancy should a
separate opt-in test build enable bounded refill. Sustained bidirectional
traffic, DHCP/ARP, and a long-duration run are acceptance gates; a successful
compile or ownership unit test alone is not RX validation.


## Index publication ambiguity hardening (2026-12-02)

A second review of the concrete DMA wrapper confirmed that
`Ath10kDMABuffer::syncForDevice()` delegates to
`IODMACommand::synchronize(kIODirectionOut)` and returns only a boolean. The
wrapper does not establish whether a failed synchronization leaves the staged
producer index invisible to the device. A generic retry after this failure
would therefore be unsafe.

The refill publisher contract now returns an explicit
`RXIndexSyncResult`:

- `Published`: device visibility is confirmed; the FIFO and ownership may be
  committed.
- `NotVisible`: the publisher can prove the staged index was not published;
  retry is permitted.
- `Uncertain`: visibility cannot be determined; the refill FIFO is poisoned.
  It retains its IDs and host ownership, rejects further enqueue/peek/commit,
  and can only be re-armed after a confirmed RX ring reset.

The host fake publisher covers both a provably-not-visible failure followed by
a successful retry, and an ambiguous failure that quarantines the queue.
This deliberately does not pretend that the current IOKit DMA wrapper can
produce `NotVisible`; any future production adapter must report
`Uncertain` on an unqualified sync failure. The refill helper remains
unintegrated and RX recycle remains disabled.

## HTT ring accounting and PADDR fragment audit (2026-12-02)

A source-level audit of the production HAL established the following facts:

- The production ring has 2048 32-bit address entries. Initial setup posts
  kHTTRxPosted = 1023 addresses and writes that value to word 0 of the
  8-byte index DMA page. The software producer cursor is initialized to 1023.
- The HAL currently writes and synchronizes only index-page word 0 when
  publishing new buffers. Word 1 is exposed as a diagnostic property, but the
  production path does not read it as a firmware consumer cursor.
- Therefore a generic "free slots = producer minus consumer" calculation
  cannot be implemented from the currently demonstrated HAL state. The
  producer can only advance in response to buffers actually returned by the
  firmware, and the refill worker must preserve the bounded fill-level policy.
  Linux ath10k reads the shared alloc index, appends addresses, and documents
  keeping the ring below half full to avoid replenishment overruns
  (see Linux drivers/net/wireless/ath/ath10k/htt_rx.c and htt.h).
- The PADDR parser preserves the in-order indication's frag metadata bit
  (f[9] bit 6) and validates header/count/length bounds. Linux ath10k's
  ath10k_htt_rx_in_ord_ind() reads this bit for diagnostics, then continues
  through the normal PADDR-pop/A-MSDU processing path; it does not equate this
  bit with a standalone 802.11 fragment or discard the complete indication.
  Production HAL therefore records the bit but applies discard only from each
  PADDR entry's own flags. The frame still goes through the existing mode/DONE
  checks and net80211 input path.
- This bit is distinct from the separate HTT message type
  HTT_T2H_MSG_TYPE_RX_FRAG_IND (0x0a). Linux has a dedicated handler for that
  legacy message: it pops an implicit ring buffer, rejects chained/aggregated
  or non-RAW data, adjusts crypto/FCS trailers, and passes the resulting
  fragment upward. Our HAL previously misrouted 0x0a into the ordinary
  RX_IND range parser; it now fails closed and counts the unsupported event
  rather than interpreting an unrelated layout as an RX range list. Full
  handling still requires implementing the dedicated buffer-pop/lifetime path.
- The 8-byte PADDR entries follow Linux `htt_rx_in_ord_msdu_desc` layout:
  `u32 msdu_paddr`, `u16 msdu_len`, `u8 fw_desc`, `u8 reserved`. The production
  discard test is bit 0 of `fw_desc` (entry byte 6), not a separate RSSI byte;
  the HAL comment was corrected accordingly. The HAL currently validates and
  uses the address and discard bit but does not yet validate `msdu_len` against
  the RX descriptor length.
- Linux's PADDR path also uses `msdu_len` when constructing each received MSDU,
  reads `rx_desc->frag_info.ring2_more_count` to collect chained buffers, and
  groups MSDUs until `RX_MSDU_END_INFO0_LAST_MSDU` marks the end of an A-MSDU.
  The current HAL dispatches each returned address independently and has not
  implemented those chain/A-MSDU lifetime rules. This is a separate RX data
  correctness blocker even though the indication-level frag bit is no longer
  treated as a blanket discard condition.
- Refill integration remains blocked until returned-buffer-to-ring-slot
  accounting, index publication visibility, descriptor DONE/length semantics, and chained-buffer/A-MSDU lifetime are all
  proven. RX recycle remains disabled.


## PADDR MSDU length propagation (2026-12-02)

- Linux ath10k's 32-bit in-order PADDR path uses each entry's `msdu_len` directly
  as the payload length after the RX descriptor, and checks the descriptor's
  MSDU_DONE bit. It does not use the RX descriptor's `msdu_start` length as the
  normal PADDR payload length. The HAL's prior `buf + 24` length read was therefore
  not the authoritative in-order PADDR length.
- The HAL now parses each 8-byte PADDR entry into address, `msdu_len`, firmware
  descriptor and reserved byte; carries the length through deferred DONE retry;
  and uses that entry length for frame bounds and delivery. Length is checked
  against the fixed pool payload window before reading the frame.
- This does not yet implement multi-buffer monitor-mode A-MSDU reconstruction
  or legacy RX_FRAG_IND. RX recycle remains disabled. Tests were updated but have
  not been executed; Sequoia build remains unverified.


## PADDR payload window validation (2026-12-02)

- 将普通 in-order PADDR entry 的 `msdu_len` 边界检查抽成纯逻辑
  `rxPayloadWindowValid()`：先验证 payload offset 不超过 DMA buffer，
  再以减法后的剩余窗口检查最小/最大长度，避免无符号减法下溢。
- 生产 PADDR dispatch 使用同一 helper，当前固定 payload offset 为 300，
  pool buffer 为 2048 bytes，普通 802.11 交付最小长度仍为 24 bytes。
- 单测覆盖最小长度前/正好边界、最大 payload window、超出 1 byte、
  offset 超过 buffer 及 buffer 小于 offset。测试代码已更新但尚未执行；
  不代表生产构建或真机 RX 已通过。

- 进一步消除 RX payload 起点的重复常量：`kHTTRxPayloadOffset` 现在从
  RX_RING_CFG 的 `msdu_payload_offset` 项（75 个 4-byte word）定义，并以
  `static_assert` 保证与实际提交给固件的 descriptor offset 一致；
  PADDR 和 legacy RX dispatch 均使用该常量，避免固件 descriptor layout
  与 host payload pointer 漂移。


## PADDR offload indication handling (2026-12-02)

- Linux `HTT_RX_IN_ORD_IND_INFO_OFFLOAD_MASK` 为 bit 5（`0x20`），
  fragment 为 bit 6（`0x40`）。旧 parser 只记录 fragment，遗漏了 offload。
- parser 现在同时提取两个独立标志。由于 Linux ath10k 对 offload list
  有独立处理函数，HAL 尚未实现该路径，因此对 offload indication 的所有
  entry 强制走 discard 状态，不进入普通 Native Wi-Fi / Ethernet dispatch；
  仍执行 PADDR 地址校验、ownership 转移和 DMA sync。
- 新增 offload indication/entry drop 诊断计数，以及 bit5、bit6、双 bit
  和均未设置的 parser 单测。测试尚未执行；该改动不宣称 offload 功能可用。

- 将 offload/entry discard 的组合决策抽成 `rxPaddrEntryDiscarded()`，
  生产 dispatch 与单测共用，覆盖普通 entry、per-entry discard bit、
  indication offload bit 及两者同时存在的情况。offload entry 不会进入
  普通帧投递；当前 recycle 仍关闭，因此 buffer 保持 host-owned。


## PADDR diagnostic unit correction (2026-12-02)

- Linux `ath10k_htt_rx_pop_paddr32_list()` iterates the indication's
  `msdu_count` and each PADDR descriptor is one MSDU entry. In monitor-mode
  A-MSDU handling, one logical MSDU can additionally consume chained fragment
  buffers; therefore counting each PADDR entry as a complete MPDU is not
  semantically justified.
- Renamed the HAL counter/diagnostic from `rxPaddrMpdus` /
  `ath10k-rx-paddr-mpdus` to `rxPaddrMsdus` /
  `ath10k-rx-paddr-msdus`. PADDR dispatch no longer increments the generic
  `rxMpdus` counter; that counter remains associated with the legacy MPDU
  indication path.


## Decapsulation / FCS audit (2026-12-02)

- Linux ath10k `ath10k_htt_rx_msdu()` distinguishes decap formats:
  RAW removes the trailing 4-byte FCS; Native Wi-Fi performs no generic
  FCS trim; Ethernet-II and 802.3 SNAP/LLC are handled as Ethernet decap
  formats rather than blindly trimming four bytes.
- Current HAL dispatches mode 1 to Native Wi-Fi and mode 2 to Ethernet input;
  other modes (including the RAW path) are dropped. Therefore no generic
  FCS removal is added to either supported path. Removed an empty/no-op
  FCS-trim placeholder from Ethernet delivery because it falsely implied
  that a reliable FCS-presence test existed.
- This establishes the reference behavior but does not prove the QCA9377
  firmware's runtime mode mapping or payload contents on macOS hardware;
  that still requires descriptor capture / device validation.


## RX decapsulation format audit (2026-12-02)

- Linux `rx_desc.h` defines `RX_MSDU_START_INFO1_DECAP_FORMAT_MASK`
  as `0x00000300`, LSB 8, with four values: RAW (0), Native Wi-Fi
  (1), Ethernet-II/DIX (2), and 802.3 SNAP/LLC (3).
- Added a shared `RXDecapFormat` enum and pure extraction helper. The PADDR
  dispatcher now names the two implemented delivery formats explicitly:
  Native Wi-Fi and Ethernet-II/DIX.
- RAW and 802.3 SNAP/LLC remain fail-closed. SNAP/LLC is not an Ethernet-II
  frame: its payload is DA/SA/length followed by RFC1042 LLC/SNAP. Passing it
  unchanged to BSD `if_input` would misrepresent its link-layer framing.
  Added separate PADDR drop counters for these two formats so hardware
  observations can determine whether either mode occurs in practice.
- Tests cover all four two-bit values and verify neighboring descriptor bits
  do not affect the format extraction. Tests have been authored but not run.
- This change does not implement A-MSDU grouping, SNAP/LLC conversion, or
  validate the firmware's runtime descriptor offset on physical hardware.


## PADDR A-MSDU grouping finding (2026-12-02)

- The normal Linux in-order PADDR path first builds a list of returned MSDUs,
  then repeatedly calls `ath10k_htt_rx_extract_amsdu()`. That helper groups
  list entries until the RX descriptor's `RX_MSDU_END_INFO0_LAST_MSDU` bit
  is observed. A single indication may contain multiple A-MSDUs, and the
  extraction loop handles them separately.
- This is distinct from monitor-mode chained-buffer reconstruction:
  `ath10k_htt_rx_handle_amsdu_mon_32()` uses each PADDR entry's `reserved`
  byte as `last_frag` while consuming following PADDR addresses.
- Therefore the PADDR entry `reserved` byte is not a general-purpose A-MSDU
  boundary marker, and the indication-level `frag` bit is not a substitute
  for `LAST_MSDU`. Correct normal-mode grouping requires locating and
  validating the exact QCA9377 RX descriptor `msdu_end.info0` field and
  retaining every member buffer until the complete group has been assembled.
- The current HAL still dispatches individual PADDR entries independently;
  A-MSDU correctness is consequently not yet established. Do not enable RX
  recycle or claim full RX support until the descriptor offset, LAST_MSDU
  parsing, multi-MSDU grouping, and group-wide ownership/error rollback are
  implemented and tested.


## QCA9377 RX descriptor boundary guard (2026-12-02)

- Linux `core.c` selects `qca988x_rx_desc_ops` for QCA9377 PCI hardware.
  The project programs the legacy RX descriptor-v1 offsets using the
  `htt_rx_ring_rx_desc_offsets` order from Linux `htt.h`; in that order
  `msdu_end_offset` is word 10 (40 bytes). In `rx_msdu_end_common`,
  `info0` follows the two 16-bit checksums, key-id, classification byte,
  and 10-byte WAPI PN, placing `info0` at descriptor byte offset 56.
- Added named constants and a compile-time assertion that the field remains
  inside the programmed descriptor area before payload offset 300.
- `RX_MSDU_END_INFO0_FIRST_MSDU` is bit 14 and
  `RX_MSDU_END_INFO0_LAST_MSDU` is bit 15. A non-aggregated standalone
  MSDU has both flags set. A-MSDU members do not all have both flags.
- Until multi-entry A-MSDU assembly is implemented, PADDR entries without
  both flags are now fail-closed and counted as
  `ath10k-rx-paddr-non-standalone-drops`; they are not passed to macOS as
  independent frames. The common function tail is retained so future buffer
  lifecycle/recycle logic is not bypassed by this drop.
- Added pure boundary parser tests for first-only, last-only, neither, and
  standalone flags, including unrelated info0 bits. Tests are authored but
  have not been executed.
- This is a defensive stopgap, not A-MSDU support. RX recycle remains disabled.


## Bounded A-MSDU group accumulator (2026-12-02)

- Added allocation-free `RXAMSDUGroup<MaxMembers>` metadata accumulation.
  It accepts a standalone FIRST+LAST entry, opens a group on FIRST-only,
  appends continuation entries, and exposes the complete ordered member list
  only after LAST. The caller explicitly clears a completed group before
  starting the next one; this permits multiple groups in one indication and
  groups spanning indications.
- The helper fails closed on continuation without an open group, nested
  FIRST, duplicate buffer IDs, and capacity overflow. Every malformed/overflow
  path clears partial membership so callers cannot accidentally deliver a
  prefix as a complete frame. A reset/clear also discards an incomplete group.
- Added host tests for standalone, cross-indication assembly, consecutive
  groups, malformed boundaries, duplicate IDs, overflow, and reset.
- This is deliberately a pure metadata primitive, not yet wired into the
  production PADDR path. It assumes each appended member has already passed
  pool DMA synchronization and descriptor DONE validation. Production
  integration still needs group-wide pending/retry and ownership semantics:
  no member may be delivered or recycled until every member is ready and the
  target net80211/BSD delivery contract for each decap format is established.
  RX recycle remains disabled; tests/build have not been run in this
  environment.


## A-MSDU delivery contract audit (2026-12-02)

- Linux ath10k does not concatenate normal in-order A-MSDU members into one
  synthetic 802.11 frame. It extracts each MSDU and passes members to mac80211
  in order. The Linux path sets `RX_FLAG_AMSDU_MORE` on every member except
  the last and `RX_FLAG_ALLOW_SAME_PN` on subsequent members so duplicate /
  replay handling understands that the subframes share MPDU sequence and PN.
  References: Linux
  [ath10k htt_rx.c](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/ath/ath10k/htt_rx.c)
  and
  [mac80211 RX flags](https://www.kernel.org/doc/html/latest/driver-api/80211/mac80211.html).
- The current macOS HAL calls its normal 802.11 input path once per frame and
  has no verified equivalent of those Linux per-subframe RX metadata flags.
  Therefore simply forwarding every Native Wi-Fi member as an independent
  ordinary 802.11 frame is not yet proven correct; net80211 may apply duplicate
  sequence / replay checks without knowing the members belong to one A-MSDU.
- Ethernet-II decap entries are individual Ethernet frames and can ultimately
  use the BSD input path individually, but group completion and all-member
  readiness must still be enforced before dispatch to avoid partial delivery
  when a later member is malformed or unavailable.
- The accumulator now retains each member's decap-format value along with its
  buffer ID and length. Native Wi-Fi A-MSDU delivery remains blocked pending
  confirmation of the macOS IO80211/net80211 contract or an explicit safe
  adaptation. Do not synthesize a concatenated 802.11 frame without verifying
  the firmware payload layout and macOS receive semantics.


## A-MSDU accumulator hardening and receive-stack contract (2026-12-02)

- Hardened `RXAMSDUGroup`: zero-length members are rejected; all members in
  one group must have the same decapsulation format; format mismatch clears
  the entire partial group. Added tests for both rejection cases.
- The OpenBSD-derived net80211 receive path used by itlwm handles a native
  802.11 A-MSDU by examining the QoS A-MSDU-present bit in the MPDU header and
  parsing the aggregate's serialized subframes in `ieee80211_amsdu_decap()`.
  It does not expose Linux mac80211's per-MSDU `RX_FLAG_AMSDU_MORE` /
  `RX_FLAG_ALLOW_SAME_PN` receive metadata contract.
- Therefore the current `deliverRx80211Frame()` path cannot safely accept
  firmware-split A-MSDU members as ordinary independent Native Wi-Fi frames,
  nor can the HAL safely concatenate them without proving each PADDR member's
  exact header/payload layout and preserving the original MPDU QoS/sequence/
  security metadata. Keep non-standalone Native Wi-Fi members fail-closed.
- The current PADDR worker also dispatches immediately-ready entries directly
  while not-DONE entries enter `RXPendingQueue` for later retry. That permits
  later ready entries to overtake an earlier pending entry. A future group
  integration must first replace this split fast-path/retry behavior with one
  ordered per-buffer work queue (or equivalent sequence-preserving transaction
  queue), then gate group delivery on every member being DONE, synchronized,
  validated, and ownership-safe. The present helper alone does not solve that
  production ordering problem.
- Ethernet-II members remain candidates for per-MSDU BSD input only after the
  complete group has passed validation. No production grouping or recycling
  was enabled in this change.


## Ordered PADDR work-queue primitive (2026-12-02)

- Added allocation-free `RXOrderedQueue<BufferCount>` as the next production
  integration seam. Unlike the legacy retry-only queue, it accepts a complete
  PADDR batch atomically, rejects duplicate IDs/capacity overflow without
  partially enqueuing, and exposes a non-destructive head peek.
- The only removal operation is `commitHead(expected)`. A caller cannot
  commit a later entry while an earlier descriptor is still pending; the head
  remains visible across repeated peeks until its exact ID/status/length tuple
  is committed.
- Host tests now cover FIFO order, head blocking, wrong-head commit rejection,
  queue-empty behavior, wraparound, batch duplicate rejection, capacity
  overflow, and reset.
- This is deliberately a helper-only change. `Ath10kHal` still uses the old
  split immediate/pending paths; the new queue is not yet wired into production.
  The next integration must preflight/atomically enqueue all returned IDs
  before changing ownership, then drain only the head. If capacity or validation
  fails after firmware returned buffers, those IDs must remain host-owned and
  quarantined rather than being silently lost or recycled.
- Tests and the Sequoia production build have not been run in this environment.
  RX recycle remains disabled; Native Wi-Fi A-MSDU delivery remains fail-closed.


## Production PADDR ordering integration (2026-12-02)

- Replaced the production retry-only `RXPendingQueue` member with
  `RXOrderedQueue`. Every validated PADDR indication is converted to one
  bounded work batch and preflighted before ownership changes; the complete
  batch is then transferred to host ownership and appended in indication order.
- Removed the ready-entry fast path. Both initially-DONE and not-yet-DONE
  entries now use the same queue and worker. The worker synchronizes the pool,
  peeks only the head, and commits it only after processing that exact
  ID/status/length tuple. A not-DONE head or ownership mismatch remains in
  place and blocks every later entry until a subsequent pump or ring reset.
- Queue-capacity/preflight failure is fail-closed: a valid returned batch is
  marked host-owned and withheld rather than partially dispatched. A
  post-preflight insertion invariant failure also withholds host-owned buffers.
- Recycle remains disabled. If a future build enables it, a repost failure
  retains host ownership and does not cause the frame to be delivered again.
- This change establishes per-entry indication ordering. It does not yet
  implement group-wide A-MSDU validation/delivery; Native Wi-Fi non-standalone
  members remain dropped. Tests/build/hardware validation have not been run.


## RX recycle hard-disable guard (2026-12-02)

- Production review found that `ath10k_rx_recycle=1` could still enable the
  legacy per-buffer repost path even though the DMA index synchronization API
  cannot distinguish a confirmed-not-visible failure from an ambiguous one.
  In that case firmware may have observed a staged producer index while the
  host retains ownership, so retrying or reusing the buffer is not proven safe.
- The boot argument is now explicitly ignored (with a log message when set),
  and `rxRecycleEnabled` is forced false. This closes the experimental opt-in
  for both explicit-PADDR and legacy RX paths; it does not implement refill.
- Re-enable only after production uses the bounded refill transaction with a
  proven index-publication visibility/quiesce contract and reset recovery.
  No build or test has been run for this change.

## Production A-MSDU integration review (2026-12-04)

A follow-up source review of the current Sequoia production HAL
(`refport/itlwm/itlwm/hal_ath10k/Ath10kHal.cpp`) supersedes the earlier
statement that PADDR entries are still dispatched independently:

- `serviceHttRxPaddr()` now validates and transfers ownership for the complete
  indication, then inserts its entries into the serialized ordered queue.
  `retryPendingRxPaddr()` synchronizes the pool once for the queued batch and
  processes only the ordered head; a not-DONE head blocks later entries.
- `serviceOneRxPaddr()` reads `RX_MSDU_END_INFO0_FIRST_MSDU` /
  `LAST_MSDU` through the shared `RXAMSDUGroup` accumulator. It binds an
  incomplete group to the PADDR peer/vdev/TID context and refuses to carry a
  group across the end of one indication.
- Ethernet-II groups are validated member-by-member (host ownership, DONE,
  first/last boundary, decap format and PADDR payload length), and all BSD
  mbufs are allocated/copied before the group is submitted to `if_input()`.
  This avoids delivering a prefix when a later member is malformed or cannot
  be allocated. Each Ethernet subframe is delivered as its own Ethernet packet.
- Native-Wi-Fi A-MSDU groups are deliberately dropped: the current code does
  not synthesize the per-subframe 802.11/QoS/security context required by
  net80211. RAW and SNAP/LLC remain fail-closed. Fragment and offload
  indications remain unsupported and are dropped.
- On malformed/incomplete groups, the whole accumulated group is dropped.
  Buffers remain host-owned because production RX recycle is still disabled.
  The opt-in recycle code queues processed members only after CPU reads and
  delivery/copy work have completed; it is not enabled or validated for use.

The current code therefore has a bounded normal-mode A-MSDU grouping and
Ethernet-II delivery path, but this is source-level progress only. Remaining
gates are: verify the QCA9377 firmware's descriptor offset/bit semantics on
hardware; confirm that a PADDR indication always contains a complete A-MSDU;
exercise malformed, not-DONE, queue-pressure and reset interleavings; implement
or explicitly continue to reject Native-Wi-Fi A-MSDU, RAW/SNAP and legacy
`RX_FRAG_IND`; run the full host checks and Sequoia Release build; and only
then perform controlled USB-EFI RX validation with recycling disabled.

### Connection-transition invalidation (2026-12-04)

A lifecycle gap was found during the follow-up review: an incomplete A-MSDU
could remain in the accumulator after net80211 returned to SCAN. The accumulator
is owned by the serialized WMI/RX pump, while `handleNewState()` can run in a
different callback context, so directly clearing it from the state callback
would introduce a data race.

The production HAL now uses `rxAmsduResetPending` as a handoff:
`handleNewState(S_SCAN)` sets the request under `wmiPumpStateLock`; the next
`wmiPumpOnceBody()` consumes it and drops the incomplete group before retrying
or dispatching any queued PADDR entries. This preserves single-owner mutation
of the accumulator and prevents a partial group from crossing an association
attempt. The request flag is initialized with the HAL state.

This is a source-level lifecycle fix. The existing host test already exercises
clearing an incomplete `RXAMSDUGroup` and rejecting a continuation without a
new FIRST marker; the full host suite and Sequoia build have not yet been run.
