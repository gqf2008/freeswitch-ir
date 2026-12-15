# 独立架构评审：事件循环媒体数据面 10x 方案

评审对象：`docs/review/media-dataplane/redesign.md`（基线 `831329c032`）
评审范围：FreeSWITCH 核心媒体/桥接架构（只读审查；结合 `src/switch_rtp.c`、`src/switch_rtp_pump.c`、`src/switch_core_media.c`、`src/switch_core_media_bug.c`、`src/switch_ivr_bridge.c`、`src/switch_core_io.c`、`src/switch_core_state_machine.c`、`src/switch_core_session.c`、`src/switch_channel.c`）

## 总体判断

方向正确：把“每包唤醒会话线程并经过 ring 交接”作为根因，设计事件循环 lane 内收/转发、lane 内改写 RTP 头、会话线程只做控制面，是消除每包拷贝/锁/唤醒的必要方向。现有 `proxy_media` 已经证明“不做编解码的 RTP 转发”在架构上可行，但也暴露了很多必须显式冻结的语义边界（DTMF、RTCP、超时、统计、SSRC/seq 改写、媒体 bug 等）。

但当前文档仍停留在架构方向层面：**没有定义会话线程退出 `read_frame` 后桥接控制循环、消息/状态机、定时器、DTMF、RTCP、统计、挂机/重协商等待的替代契约，也没有定义 leg/route 所有权与回退的精确状态机**。如果直接按现在文档实现，首期最容易出现“快路径能转发 G.711，但桥接控制、DTMF、RTCP、媒体超时、录音/应用注入、re-INVITE/hold/transfer 语义不完整”的问题。结论是 **ACCEPT WITH CHANGES**，首期必须补齐下述不变量和接口后再动核心代码。

---

## Findings

### F-01 [BLOCKER] 会话线程退出媒体帧消费后，bridge/状态机/控制消息没有替代等待与唤醒契约

- **证据**：文档 §3.3（“不再每包 `switch_rtp_read()` 返回媒体帧；需改造 bridge/会话等待逻辑，使其在 `FAST_RELAY` 下只等控制事件/定时”）、§3.1、§3.2。
  真实代码中 `audio_bridge_thread()` 的整个控制循环挂在 `switch_core_session_read_frame()` 上：`src/switch_ivr_bridge.c:356,430-822`，读帧在 `:799`，写对端在 `:818`；循环内才执行 `switch_ivr_parse_all_messages()`、`switch_core_session_dequeue_event()`、DTMF 转发、`CF_TRANSFER/CF_HOLD/CF_SUSPEND/CF_BRIDGED` 检查、`answer_limit`、`switch_channel_media_ack()`、private event 检查、bridge 起始 `DEFAULT_LEAD_FRAMES` 逻辑（`src/switch_ivr_bridge.c:33,558,611,775`）。
  阻塞读期间，消息/状态唤醒依赖 `switch_rtp` 读路径反复调用 `switch_ivr_parse_all_messages()`（`src/switch_rtp.c:6917`）以及会话消息队列的 `kill_channel + wake_session_thread`（`src/switch_core_session.c:1050-1065,1446-1503`）。状态机在非状态切换时只是睡眠/等事件（`src/switch_core_state_machine.c:528-715`）。
- **触发/影响**：任何 `FAST_RELAY` 通话中，如果两个会话线程都停在新的“控制等待”中而没有接入上述所有唤醒源，则：re-INVITE/hold/transfer/挂机消息可能延迟到下一次超时才处理；`CF_SUSPEND/CF_HOLD/CF_TRANSFER` 无法及时打断转发；`input_callback`/event/DTMF/answer timeout/`bridge_pre_execute_app`/`media_ack` 逻辑缺失；极端情况下挂机后 bridge 线程不退出、两腿仍被 lane 转发。
- **建议**：首期先定义并实现一个显式的会话媒体控制等待原语（例如 `switch_core_session_media_wait(session, timeout)` / per-session control cond），它必须被以下事件唤醒并保持顺序：`switch_core_session_queue_message`/`queue_event`/`queue_private_event`、`switch_channel_set_state`/`switch_channel_hangup`/`kill_channel`、`switch_channel_queue_dtmf`、媒体 timer/超时、lane 控制事件、pause/hold/transfer flag 变更。把 `audio_bridge_thread` 重写为“等待控制事件和定时边界 + 处理控制逻辑”的事件驱动循环，并在文档中逐项列出原 `read_frame` 循环里所有副作用的替代实现。禁止在未定义该契约前进入实现阶段。

### F-02 [BLOCKER] DTMF/RFC2833 的所有权和语义未定义（不是“如需要”级别的可选点）

- **证据**：文档 §3.2 只写“DTMF/RFC2833（如需要）”写入控制事件队列。
  真实语义有三条不同路径：
  1. 普通（非 proxy）RTP 读路径在 `src/switch_rtp.c:727-884` 的 `handle_rfc2833()` 解析 RFC2833，按 `in_digit_ts/seq/duration/interleaved` 去重并 `switch_rtp_queue_rfc2833_in()`（`:808,860`），随后在 `switch_core_media_read_frame()` 中被取出并 `switch_channel_queue_dtmf()`（`src/switch_core_media.c:3064-3068`）。
  2. `switch_channel_queue_dtmf()` 会触发 `switch_core_session_recv_dtmf()` 的钩子（`dmachine`、`event_hooks.recv_dtmf`、如 `bridge_terminate_key` 的 `sb_on_dtmf`），放入 channel DTMF 队列，并调用 `switch_core_media_break()`（`src/switch_channel.c:504-575,641-711`）。bridge 再消费该队列、调用 `input_callback`、执行 `bridge_filter_dtmf`、向对端 `switch_core_session_send_dtmf()`（`src/switch_ivr_bridge.c:676-717`）。
  3. `proxy_media` 在 `handle_rfc2833()` 里明确跳过解析（`!PROXY_MEDIA` 条件，`src/switch_rtp.c:727`），RFC2833 包作为原始包从 A 腿直通到 B 腿（`SFF_PROXY_PACKET`，`src/switch_core_media.c:2967-2970`；`switch_rtp_write_frame()` 的 proxy fast pass，`src/switch_rtp.c:10035-10120`）。
  另外出向 DTMF（`switch_core_session_send_dtmf()` / `switch_rtp` 的 `SFF_RFC2833`/`te` 发送）、CNG、`recv_te`、`PASS_RFC2833`、DTMF 事件 `SWITCH_EVENT_DTMF`（`src/switch_channel.c:678`）、`in_dtmf_packet_count` 统计都挂在读/写路径上。
- **触发/影响**：快路径若直接转发 RFC2833 包而不解析，普通桥接的 `input_callback`、`bridge_terminate_key`、`bridge_filter_dtmf`、应用/键盘事件、`switch_channel_has_dtmf()`、DTMF 事件全部丢失；若只解析不上报或只上报不转发，又会出现按键被“吃掉”或重复；两腿协商的电话事件 PT 不同（动态 PT 常见）时，原样拷贝 payload type 会把对端不认识的 PT 发出去；两腿分别有不同 seq/ts 基准时，RFC2833 重传/结束事件的去重和时序会错。
- **建议**：首期必须显式冻结至少一种策略并在 eligibility 中强制：
  - 策略 A（建议先实现）：lane 在快路径内解析 RFC2833（复用/抽出 `handle_rfc2833` 的状态机），按原有时序转发时同时把完成 digit 以有序控制事件送给会话线程；定义事件与原始包转发的先后、去重、PT/seq/ts 映射、`bridge_filter_dtmf` 是否在 lane 生效、`PASS_RFC2833` 行为；
  - 策略 B：首期禁止携带 `CF_ACCEPT_CNG`/DTMF 钩子/`bridge_filter_dtmf`/`bridge_terminate_key`/inband DTMF 的通话进入快路径，但这必须在 eligibility 中逐项列出，不能留给“如需要”。
  还要定义出向 DTMF 在快路径中的发送通道（会话线程产生 RFC2833 包经 lane 发送时必须与 relay seq/ts 共享同一出向序列，而不是两套 seq 计数器）。

### F-03 [BLOCKER] RTCP、media timeout、统计、CDR/挂机所需的不变量没有在 lane 与会话线程间重新归属

- **证据**：文档 §3.2/§3.3 仅称“lane 上报 RTCP 等低频控制事件；会话线程读取 last_rx/last_tx 快照做超时；RTCP 生成/处理在会话线程”。
  真实代码中：
  - `check_rtcp_and_ice()` 在**每个 RTP 包路径**的 `read_rtp_packet()` 中调用（`src/switch_rtp.c:7223`），也由 poll 超时分支调用（`:8709,8763`）；它依据 `write_timer.samplecount`、收包 `rtcp_stats()`（`:7411`，实现见 `:2095-2180`）生成并发送 SR/RR、处理 NACK/PLI/FIR/TMMBR（`:2732-3120`）。没有每包输入，SR/RR 的包数/字节数/最大 seq/抖动/丢包周期统计都是错的。
  - `media_timeout` 在 `read_rtp_packet()` 每收到包刷新 `last_media`（`src/switch_rtp.c:6970-6972`），超时由 `check_timeout()` 在无包/超时分支触发（`:8364-8385,8646,8689-8700,9146-9147`），并且 `max_missed_packets` 的连续丢包判定在 `rtp_common_read()`（`:8689-8700,8753-8757`）；hold/unhold 时 `SWITCH_MESSAGE_INDICATE_HOLD/UNHOLD` 会切换 `max_missed_hold_packets` 和 `media_hold_timeout`（`src/switch_core_media.c:12777-12802`）。
  - 入向/出向统计（`stats.inbound/outbound`）逐包在 `src/switch_rtp.c:7500-7560`、`src/switch_rtp.c:10080-10110` 更新；`switch_rtp_get_stats()`（`src/switch_rtp.c:10340`）加 `flag_mutex` 拷贝；挂机 `switch_core_standard_on_hangup()` 调用 `switch_core_media_set_stats()` 并从 `switch_rtp_stats_t` 输出 CDR/log 统计（`src/switch_core_state_machine.c:66-130`、`src/switch_core_media.c:1871-1955`）；`switch_rtp_sync_stats()` 还计算 MOS/误差日志。
  - RTCP 收包在 `switch_core_media_read_frame()` 里通过 `switch_rtcp_zerocopy_read_frame()` 触发 `SWITCH_EVENT_RECV_RTCP_MESSAGE`（`src/switch_core_media.c:2982-3060`）；发送 RTCP 事件在 `switch_send_rtcp_event()`（`src/switch_rtp.c:2660` 起）。
- **触发/影响**：会话线程不再读包后，若仅靠 timer 读取 `last_rx`，会丢失 `max_missed_packets` 连续丢包语义、hold 超时切换语义、媒体流超时前的 `execute_on_media_timeout`（`src/switch_core_media.c:2862-2872`）；RTCP SR/RR 里的 sender packet/octet count、high seq、jitter/loss 与真实流量不一致，对端可能误判丢包；RTCP 独立端口上的入向包没有人 poll/解析，`RECV_RTCP_MESSAGE`/SEND_RTCP_MESSAGE 事件消失；CDR/`show channels`/`uuid_dump` 统计在快路径下变成 0 或过期。另 `switch_core_session_read_frame()` 里的 `track_duration` heartbeat（`src/switch_core_io.c:150-175`）和 `CCS_ACTIVE` 置位也会消失。
- **建议**：把“每包最少统计/RTCP 状态”纳入 per-leg lane 状态的明确设计：
  - 定义 lane 逐包维护的最小字段（in/out packet/byte/seq/ts 窗口、jitter、丢包/乱序/重复计数、dtmf/cng 计数、last_rx/last_tx、SSRC/PT 映射状态、hold/timeout 模式计数）和快照一致性方案（如每控制 checkpoint/无锁 double-buffer，禁止 torn read）；
  - 明确 RTCP SR/RR 归属：要么 lane 在内部按间隔生成发送（利用 lane 本地计数和出向时间基准），要么会话线程通过 lane 控制命令取得一致快照后生成并由 lane 发送；无论哪种都要定义与 SRTP/RTCP-MUX/独立 RTCP socket 的交互；
  - 明确入向 RTCP 包（独立 socket/RTCP-MUX 已排除时，普通 RTCP socket）如何从 lane 交给会话线程/解析并触发事件；
  - 定义 timeout 状态机（正常/hold/unhold、max_missed_packets、execute_on_media_timeout 优先于 hangup）与定时器实现，保证与 legacy 结果一致并纳入回归 oracle；
  - 把 `switch_core_media_set_stats`/CDR/`uuid_dump` 使用的刷新点改为 lane 快照同步，不能只在挂机时读到旧值。

### F-04 [BLOCKER] eligibility、leg/route 生命周期与“legacy 回退”不是可落地状态机；与现有 `switch_rtp_pump` 及并发路径冲突

- **证据**：文档 §3.2 只列出 `LEGACY_SESSION / FAST_RELAY / FALLBACK/CONTROL_ONLY`、`route_add/route_remove`、quiesce + ack、generation；“控制面更新通过 lane 控制邮箱串行执行，或使用 RCU/epoch 发布”，但没有状态转换触发条件、失败语义、超时、谁持有哪些字段。
  现有代码里 `switch_rtp_t` 同时被会话线程、SIP/re-INVITE 线程、API 线程访问：大量路径会 `switch_rtp_pump_detach_session()`（`src/switch_rtp.c:3300,3311,3414,3689,3775,5600,5856,5931,6171`），修改 flags/remote_addr/interval/codec/DTLS/ICE/RTCP（`switch_rtp_set_remote_address` `:3753`、`switch_rtp_change_interval` `:5088`、`switch_rtp_udptl_mode` `:3680`、`switch_rtp_activate_rtcp` `:5590`、`switch_rtp_activate_ice` `:5649`）；`switch_rtp_break()` 依赖 `pump` 唤醒（`:5803-5845`）。RTP 对象字段（`seq`、`ts`、`ssrc`、`last_rtp_hdr`、`stats`、`remote_addr`、`dtmf_data`、`jb`、`flags`）目前没有按线程分区。
  同时现有配置已有 `rtp-pump-threads/slots/mode/tx`（`src/switch_core.c:2359-2377`），新方案另起 `rtp-dataplane` 配置但未说明两者互斥、优先级、启动/关闭顺序。
- **触发/影响**：race 场景包括：会话线程还在 `read_frame`/pump pop 时被加入快路径；re-INVITE/API 线程改 remote_addr/flags 与 lane 并发读写 `switch_rtp_t`；旧 pump 已 attach 同一 fd，新 dataplane 也 attach 导致双读/抢包；回退时 lane 内尚有在途 packet/待发送 buffer，legacy 恢复后旧 fd/旧 generation 事件到达（正是文档提到但要防的 UAF/复活）；控制邮箱等待 ack 时持 session mutex，lane 又要向会话线程投递事件/回调，可能死锁。`route_add` 失败或 lane ack 超时没有任何状态处置（退不回 legacy 还是挂断）。
- **建议**：首期设计必须冻结：
  1. 单一权威状态机（建议 `UNATTACHED -> QUIESCING_IN -> FAST_RELAY -> QUIESCING_OUT -> UNATTACHED/FALLBACK`），列出每个转换的触发者、允许的前置条件、被拒绝的条件、超时/失败结果、是否可重试、哪些包可丢/不可丢；
  2. 明确排他所有权：进入快路径前必须等所有 legacy reader/writer 退出（包括 `switch_rtp_pump` pop、`switch_rtp_read`、`switch_rtp_write_raw`/RTCP 发送、`switch_rtp_break` 等），或把 RTP 写入口也统一迁到 lane 控制消息；给出屏障/ack 的具体等待方式和锁顺序；
  3. 定义 `switch_rtp_t` 中哪些字段归 lane 独占、哪些是只读/原子快照、控制面如何只通过 mailbox 更新；禁止 lane 与 legacy 同时访问同一 mutable 字段；
  4. 明确定义与旧 pump 的互斥配置（例如 `rtp-dataplane` 开启时强制 `rtp-pump-threads=0` 或内建替换），以及关闭/重配置顺序；
  5. 所有回退触发点（re-INVITE、codec/PT/interval 变化、media bug、录音、SRTP/DTLS/ICE/RTCP-MUX、hold、pause、endpoint 非 RTP 等）要列成表，每个触发都能同步断言“回退完成/超时策略”，并纳入 churn 测试。

### F-05 [BLOCKER] 缺少“bridge 对（pair）级路由与语义模型”：当前 bridge 是两条独立会话线程循环，不能仅按 per-leg 描述

- **证据**：文档 §3.1/§3.2 以 per-leg 状态和 `fd->leg` 路由描述转发，§3.2 提到“同 bridge 配对的两条腿优先放同一 lane”，但没有 pair 对象/双向 transform 的定义。
  实际 `switch_ivr_multi_threaded_bridge()` 会为两腿分别建立 `switch_ivr_bridge_data_t`，peer 腿经 `CS_EXCHANGE_MEDIA` 状态处理器进入 `audio_bridge_thread()`（`src/switch_ivr_bridge.c:1613-1810,979,356`），每个线程各自 `read_frame(自己)` 并 `write_frame(对端)`。也就是说现有 fast path 的“A 收包改写后发给 B”需要把原来分散在两个 bridge 循环中的读/写动作合并为一个 pair route，而且必须保证不会两个方向同时改写同一 buffer 或重复转发。
- **触发/影响**：如果只给每条 leg 注册“收到包 -> 查 route -> 改写 -> 发送”，但 route 的建立/拆除仍由两个独立 bridge 线程分别控制，会出现一方先 `route_add` 另一方尚未加入时的短暂单边转发、回退时一方先恢复 legacy 造成双发/丢包、transfer/rebridge 后 route 仍指向旧 partner。更重要的是，当前 bridge 的 per-leg 处理有副作用：passthru 切换（`switch_core_session_passthru`，`src/switch_ivr_bridge.c:510-519`）、`switch_channel_media_ack`、`CF_BRIDGE_NOWRITE/CF_LEG_HOLDING`、`bridge_filter_dtmf`、pre-bridge app 等，pair 模型需要知道这些状态，否则 lane 与 bridge 线程会各自以为拥有路由。
- **建议**：显式引入 bridge pair/route 对象，由 bridge 层在同一控制点原子建立两条腿的双向映射（包含 A->B、B->A 的 PT/SSRC/seq/ts 变换参数和暂停/方向状态），并定义 pair 的建立/拆除/迁移生命周期与单一控制序列化点；把 `audio_bridge_thread` 从“每腿读帧循环”改造成“依赖 pair 控制事件的桥接控制线程/对等协调逻辑”。文档需给出 pair 状态图及与 transfer/rebridge/suspend/hold 的转换表。

### F-06 [HIGH] 同 codec 零拷贝与现有 bridge/codec/proxy/jitter buffer/header 改写语义冲突，缺少冻结的参考模型

- **证据**：文档 §2/§3.1 声称“同 codec payload 零拷贝，RTP 头就地改写（PT/SSRC/seq/ts 偏移/payload map/marker）”。但现有两条快转路径语义不同：
  - 普通 bridge 同 codec 仍走 `switch_core_session_read_frame()`/`write_frame()`：`read_rtp_packet()` 会做 payload PT 校验（`src/switch_rtp.c:7130-7175`）、`SWITCH_RTP_FLAG_AUTOADJ`/源地址校验/DoS 检查（`:6990-7110`）、`check_jitter`、jitter buffer（`:7600-7730`）、marker/CNG、DTMF、统计等；`switch_core_session_write_frame()` 还会做 media flow、pause/hold、codec/impl 比较和 `perform_write()`（`src/switch_core_media.c:15859-16200,7135-7195`）。
  - `proxy_media` fast pass（`src/switch_rtp.c:10035-10120`）只改 SSRC 和 outbound seq，**不改 timestamp 也不改 PT（视频除外）**；而 `switch_rtp_write_frame()` 普通路径的 seq/ts 由 `rtp_common_write()` 生成（`src/switch_rtp.c:9580 起`）。文档声称统一改写 PT/SSRC/seq/ts 偏移，必须给出精确参考模型和跨腿映射公式，否则会与 `proxy_media`/原 bridge 行为不一致。
  - `video`、`UDPTL`、`CF_PROXY_MODE` 等已有分支（`src/switch_rtp.c:2517-2540` 的 pump eligibility 就明确排除了 video/UDPTL/RTCP_MUX；`switch_ivr_bridge.c:1627` 的 `CF_PROXY_MODE` 走 `switch_ivr_signal_bridge`）。
- **触发/影响**：常见但文档未排除的情况会出错：
  - 两腿同 codec 但协商了不同动态 PT（或不同 `telephone-event` PT），原样转发 PT 导致对端丢弃；
  - 两腿 ptime/framing/时钟率不同、或带 RTP header extension/CSRC，简单改 12 字节头会破坏扩展头长度/载荷边界；
  - channel 启用了 jitter buffer（或 `CF_JITTERBUFFER`/PLC/CNG）、`AUTOADJ` NAT 学习、`DETECT_SSRC`、`BYTESWAP`、VAD、NACK 等，绕过 `rtp_common_read` 后行为改变（丢包重排、PLC、DTMF 交错、NAT 端口更新）；
  - `proxy_media` 与普通 bridge 的 `CF_PROXY_MEDIA` 配置下的媒体语义/统计/DTMF 不同；快路径若接管 `proxy_media` 或在普通 bridge 上跳过 jitter buffer 而未声明，属于语义变更。
- **建议**：在文档中增加“快路径语义参考模型”表：逐项对比 legacy non-proxy bridge、proxy_media、new fast relay 的 SSRC/seq/ts/PT/marker/CSRC/ext/header 长度处理、jitter buffer、CNG、VAD、DTMF、RTCP、stats、events；给出精确映射公式和初始 seq/SSRC 连续性/回退衔接规则。首期建议把 eligibility 收紧到可证明等价的子集：纯 G.711（或显式同 impl_id/同 clock/framing/fmtp）、无 jitter buffer/PLC/CNG、无 header extension/CSRC（或实现完整保留）、无 VAD/DTMF 事件/媒体 bug、无 AUTOADJ 活跃窗口、无 proxy_media 不确定配置；并明确 `proxy_media` 是否允许复用快路径。

### F-07 [HIGH] 媒体 bug/录音/应用注入的回退触发缺失，阶段 3 推迟记录 tap 不等于首期可以安全忽略 media bug

- **证据**：文档 §2/§3.4 把录音 tap 放到阶段 3，§3.2 把“录音/媒体 bug、转码、会议/IVR/注入”列为回退触发。
  真实 `switch_core_media_bug_add()`（`src/switch_core_media_bug.c:794-1020`）在调用线程中直接构造 bug、执行 `SWITCH_ABC_TYPE_INIT`、挂到 `session->bugs` 并设置 `SSF_MEDIA_BUG_TAP_ONLY`，**不会**触发 RTP break/quiesce，也不会等待会话线程确认；它依赖会话线程下一帧 `switch_core_session_read_frame()`/`write_frame()` 中遍历 `session->bugs` 并调用回调（`src/switch_core_io.c:245-330,700-890`、`src/switch_core_media.c:16150+`）。`switch_core_media_bug_remove/pause/exec/flush/transfer_callback` 同样假定会话线程在跑媒体循环（`src/switch_core_media_bug.c:1030-1450`）。
- **触发/影响**：快路径通话中通过 `uuid_record`/`record_session`、`mod_amp`、`eavesdrop`、`detect_speech` 等动态加 bug 时，调用方会收到 `MEDIA_BUG_START`/成功返回，但录音/检测回调收不到任何帧，直到某个不相关事件触发回退（或永远收不到）；应用层播放/注入（`switch_ivr_play_say`、`switch_ivr_broadcast`、`switch_core_session_write_frame`）也会与 lane 转发同时写同一腿 socket，产生 seq 冲突/媒体乱序。
- **建议**：首期必须实现同步的“媒体语义接管”钩子：在 `switch_core_media_bug_add/remove/pause/resume/exec/transfer` 及其他写入入口（`switch_core_media_write_frame`/`switch_core_session_write_frame`、广播/播放/注入、DTMF 发送）上，若目标 leg/pair 处于 `FAST_RELAY`，必须在回调/录制开始前完成 quiesce+回退（或明确返回不支持并撤销 bug），并定义回退过程中音频是否丢帧、回调是否收到静音/补齐帧、事件顺序。还要覆盖 `switch_core_media_bug_add` 被其他线程调用与会话线程控制等待并发的锁顺序（避免持 `bug_rwlock` 等待 lane ack 时与媒体路径互锁）。

### F-08 [HIGH] 桥接控制循环里的“帧计数/定时驱动”功能没有替代方案

- **证据**：`audio_bridge_thread()` 的多处行为不是事件触发而是按读帧次数/轮询触发：
  - `DEFAULT_LEAD_FRAMES` 为 10（`src/switch_ivr_bridge.c:33`），只有 `read_frame_count >= 10` 且 `media_ack` 后才执行 `execute_on_pre_bridge`/`api_on_bridge_start`/`bridge_pre_execute_app`/视频 banner/`bypass_media_after_bridge`（`:558,611-670`）；`read_frame_count > 10` 且 private event 存在时才执行 UNBRIDGE/BRIDGE 重新处理（`:558-570`）；`media_ack` 后才有 `switch_ivr_bridge_display`/sent_update（`:775`）。
  - `answer_limit` 检查、`CF_HOLD_ON_BRIDGE`、`switch_ivr_parse_all_messages`、`switch_core_session_dequeue_event` 每轮循环一次（`:533-735`）。
  - `bridge_generate_comfort_noise` 需要会话线程持续生成静音帧（`:445-475,800-810`）；`CF_ACCEPT_CNG` 逻辑依赖帧的 `SFF_CNG`；`switch_core_session_write_frame` 中 `engine->timestamp_send += samples`（`src/switch_core_media.c:3400-3420`）和 write stats/hooks 也依赖写帧。
- **触发/影响**：会话线程不再按帧循环时，`DEFAULT_LEAD_FRAMES` 的媒体建立后置动作可能永不执行（pre-bridge app、bridge-start event、bypass_media_after_bridge 永不触发）；`answer_limit` 依赖轮询间隔而非 timer，可能延迟/不触发；comfort noise、`CF_ACCEPT_CNG`、`CF_BRIDGE_NOWRITE`/`CF_LEG_HOLDING` 语义缺失；bridge 活跃但无包（单向/静音）时状态检查停滞。
- **建议**：定义会话/桥接控制定时器模型（可挂在 lane 的定时轮或共享 timer wheel，明确精度与开销），将“lead frames 后置动作”改为明确事件（如 pair 建立完成/首包计数达到阈值/媒体 ack 事件），把 answer timeout/媒体超时/hold timeout/执行 on 钩子纳入 timer；对依赖逐帧生成的 `comfort noise`、`CF_ACCEPT_CNG`、`CF_BRIDGE_NOWRITE` 等，要么在 lane 实现等价发包/抑制策略并纳入协议测试，要么在 eligibility 中排除并回退。

### F-09 [HIGH] 写路径副作用与现有媒体流/端点抽象未纳入设计

- **证据**：文档只描述 lane 直接 `sendto` 对端，未覆盖 `switch_core_session_write_frame()`/`switch_core_media_write_frame()` 的副作用：media flow 检查（`src/switch_core_media.c:3374-3382`，`SENDONLY` 以外的 `RECVONLY/INACTIVE` 直接不写）、`CF_AUDIO_PAUSE_WRITE`/`CF_HOLD` 返回成功不写（`src/switch_core_media.c:15888-15904`）、`SFF_PROXY_PACKET`/`pass_cng` fast pass（`:15906-15914`）、`perform_write()` 的 media bug 钩子和 `write_fb` 异步写线程（`:7135-7316`）、`timestamp_send` 累加、endpoint `io_routines->write_frame` 与 `event_hooks.write_frame`（`src/switch_core_media.c:7165-7190`）、`switch_rtp_write_frame()` 的 SRTP/ICE/DTLS `rtp_write_ready()` 和统计（`src/switch_rtp.c:10035+,10308-10370`）。
- **触发/影响**：快路径绕过这些后，SDP `sendonly/recvonly/inactive`/`CF_HOLD`/`CF_AUDIO_PAUSE_WRITE`/`CF_BRIDGE_NOWRITE` 仍会错误转发；应用写入/playback/record bug 与 lane 写 socket 并发；endpoint 不是 `mod_sofia` 的 RTP 媒体（`mod_verto`、loopback、外部 endpoint 自定义 `io_routines`）可能没有 `switch_rtp` 或写语义不同；DTLS/SRTP/ICE 的发送前状态检查被绕过。
- **建议**：将 eligibility 限定到明确端点/媒体实现（至少首期仅 `mod_sofia` 且验证 `engine->rtp_session` 就绪的 RTP audio），并在 pair route 状态中包含方向/暂停/hold 标志，由控制面变更及时更新 lane 或触发回退。所有写入口必须经过统一拦截层：快路径下应用写入/媒体 bug/出向 DTMF/控制帧要么走 lane 命令（共享 seq/ts）要么同步 quiesce 回退；明确 `write_frame` hooks/统计/`timestamp_send` 的等价实现或排除条件。

### F-10 [HIGH] re-INVITE、codec/PT 变化、hold、transfer/rebridge 等动态控制转换缺少与控制线程同步的实现路径

- **证据**：文档 §3.2 把这些列为回退触发，但没有说明触发点在哪里、谁执行 quiesce、控制线程（sofia SIP 线程/API 线程）是否会阻塞、失败处理。
  实际路径：re-INVITE 由 sofia/nua 线程进入 `switch_core_media_set_sdp()`/`switch_core_media_set_codec()` 等，期间会 `switch_rtp_set_remote_address()`、`switch_rtp_change_interval()`、`switch_core_media_set_smode()`、设置 `engine->reset_codec`（`src/switch_core_media.c:3757,4752-4810,8738,9121-9150,9570`、`SWITCH_MESSAGE_INDICATE_HOLD/UNHOLD/PROXY_MEDIA` `:12777-12835`）；hold 还会通过 `switch_ivr_hold/unhold` 设 `CF_HOLD/CF_SUSPEND`（`src/switch_ivr.c:1525-1640`）；bridge 侧每轮检查 `chan_a/b` 的 `CF_TRANSFER/CF_SUSPEND/CF_HOLD/CF_LEG_HOLDING` 并可能走 `goto end_of_bridge_loop`（`src/switch_ivr_bridge.c:520-545,620-635`）；transfer 使用状态机/`CS_SOFT_EXECUTE`（`src/switch_ivr_bridge.c:1134,1184,2072`）。
- **触发/影响**：快路径下 re-INVITE 改远端地址/PT/编码方向、hold（SDP sendonly/recvonly 或 `uuid_hold`）、transfer 改 partner 时，如果 lane 还按旧 `remote_addr`/旧 PT/旧 partner 转发，会继续向旧地址发包或错误转发；如果要 quiesce，控制线程可能等待 lane ack，而 lane 回调/事件又需要会话线程锁，形成阻塞或死锁；回退完成后 bridge 线程如何恢复读帧、如何处理处于 `CF_SUSPEND`/`CF_HOLD` 的循环状态没有定义；re-INVITE 不改 codec 但改端口/地址（NAT rebinding）属于高频场景，若每次都整对回退代价高。
- **建议**：把控制面变更分为“可在线更新 route（远端地址/PT 映射/seq 偏移等原子参数更新）”和“必须 quiesce 回退（codec/时钟/framing/方向/DLS/SRTP/DTLS/ICE 变化、partner 变更）”，逐项列出由哪个线程发起、如何通过 lane mailbox 原子更新、等待 ack 时不能持哪些锁（禁止在持有 `session->mutex`/`bug_rwlock`/`codec_*_mutex` 时阻塞等待 lane）、超时后升级为挂断还是强制回退。hold/transfer 还需给出 route 清零/恢复、seq/ts 连续性策略。

### F-11 [HIGH] eligibility 判定时机与具体谓词缺失，动态条件（media bug、jitter buffer、PT、flow、proxy、CNG）会漏判

- **证据**：文档只有一句“eligible 的同 codec 音频 relay”及非目标列表；§4 只列配置草案，没有枚举判定字段、判定时机（建桥前/建桥后/媒体 ready 后/每次变更）或二次判定责任。
  现有 `switch_rtp_pump_eligible()` 已经有初步范式（`src/switch_rtp.c:2517-2540`：排除 video/UDPTL/RTCP_MUX、要求 ready==2/sock/remote 等），但新 fast relay 的语义面更广：jitter buffer（`switch_rtp` 的 `jb`/`vb` 及 channel 配置）、DTMF 状态、VAD、CNG、AUTOADJ、DETECT_SSRC、BYTESWAP、媒体 bug、`CF_PROXY_MEDIA/CF_PROXY_MODE`、`CF_JITTERBUFFER`、`CF_ACCEPT_CNG`、`CF_AUDIO_PAUSE_*`、`CF_HOLD`、`CF_SUSPEND`、`CF_TEXT/VIDEO`、media_timeout/execute_on 变量、`bridge_generate_comfort_noise`、`bridge_filter_dtmf`、`bridge_pre_execute_app`、endpoint 是否 RTP、codec `impl_id`/fmtp/ptime/channels/clock 等。
- **触发/影响**：只要漏判一个条件，就会出现“看起来语音通了但某项功能静默失效”的严重回归；且多在运行中（录音、re-INVITE、hold、SDP negotiation 完成）才变化，不能只在建桥时静态判断一次。
- **建议**：冻结一张 eligibility 必查清单（allowlist + denylist）及判定时机：pair 建立前检查双方当前状态，route 活跃期间每个触发点重新检查并 transition；明确 `same codec` 的严格定义（impl_id、编码率、clock、samples_per_packet、channels、encoded bytes、fmtp/带宽约束、PT 映射可行）；不确定一律 legacy 回退并计数/记录原因。文档应把这个谓词和触发检查点写成可测试规格。

### F-12 [HIGH] 同 lane 配对/跨 lane 队列/lane 分配没有可落地设计；现有 leg 在 bridge 建立前已分散在不同 lane

- **证据**：文档 §3.2 称“建桥时优先让两条腿同 lane；lane 分配按活跃 leg/pps 负载，不再 fd % threads；跨 lane 需支持但不作为主路径”，§3.1 只说跨 lane 每 lane SPSC TX 队列按批唤醒。
  现有 pump 的 lane 选择是 `lane = rtp_fd % threads`（`src/include/private/switch_rtp_pump.h:76` 注释、`src/switch_rtp_pump.c` attach）；RTP 对象在呼叫建立早期就创建并可能已被读取，等到 bridge 建立时再要求“同 lane”，必须迁移已注册的 fd/leg（epoll/kqueue 重新注册、在途包/状态迁移）或从创建时预留，但创建时不知道未来桥接 partner（originate/bridge/transfer）。文档没有定义 leg 迁移协议、跨 lane route 的 backpressure/丢弃/保序/生命周期、SPSC 队列满时策略、lane 故障/关闭处理。
  另外文档声称热路径“无锁、无每包原子 RMW”，但跨 lane SPSC 队列的 head/tail 至少需要 release/acquire 原子发布（或每 lane 独立单生产者读写指针），不可能完全无原子操作；需说明在哪个场景付出什么代价。
- **触发/影响**：如果首期主路径假设同 lane 但实际大量呼叫两腿在不同 lane（尤其先各自创建后 bridge），跨 lane 就是首期主路径而非边缘路径；队列满/阻塞会造成丢包或延迟，未定义行为；迁移复杂度和回退交互可能引入 UAF/丢包。lane 单线程内多腿公平性也需定义（见 F-15）。
- **建议**：首期明确选择：
  (a) 在 bridge 建立时允许“leg 迁移”并提供完整迁移状态机与测试；或
  (b) 把跨 lane 作为首期完整一等路径，定义每 lane SPSC TX 队列容量、批量唤醒节流、队列满丢包/回压策略、统计与错误语义、跨 lane 保序要求（同一 pair 单向必须保序，跨 pair 无要求）。
  同时给出 lane 分配的确定性规则（按建腿时负载/队列深度、转移策略），不再依赖 fd 取模。

### F-13 [HIGH] RTP 安全与对象生命周期不变量（源地址校验、fd 复用/generation、packet buffer 生命周期、关闭顺序）未具体化

- **证据**：文档 §3.2 只提“generation 防止旧 fd/旧事件复活（延续 CWE-672 教训）”与“refcount 保护，拆腿释放前等待 lane ack”；§3.1 说“从 lane packet pool 取 buffer…发送完成回收 buffer；跨 lane SPSC TX 队列”。
  现有 `read_rtp_packet()` 对来源过滤：`switch_cmp_addr(from_addr, remote_addr)`、AUTOADJ、ICE/DoS 检查（`src/switch_rtp.c:6990-7135`），以及异常包长度/版本/PT 校验、RTP 头扩展长度边界（`:7118-7135,7430-7460`）；发送前有 `rtp_write_ready()`/ICE/DTLS 状态检查（`:9570-9590,10308-10340`）。`switch_rtp_kill_socket()`/`switch_rtp_destroy()` 与 `switch_rtp_pump_detach_session()` 的顺序和 fd 关闭必须避免 lane 轮询已关闭 fd（`src/switch_rtp.c:5851-6000`, pump detach barrier `src/switch_rtp_pump.c:541-652`）。
- **触发/影响**：lane 若只按 fd 收包不做源地址/合法性验证，会成为 UDP 源地址伪造/放大反射入口，并可能把任意包转发给对端或触发越界头改写；packet buffer 在 `sendmsg/sendmmsg` 仍引用时被回收（异步/部分发送/EAGAIN 队列）会造成内存破坏；fd 关闭后立即被新呼叫复用，旧 generation 事件进入新 leg 或 lane 访问已释放 leg；拆腿/挂机高 churn 下 refcount/ack 超时会导致泄漏或 UAF。
- **建议**：把安全/生命周期不变量写入设计并测试：lane 收包必须保留远程地址校验策略（等价于 `switch_cmp_addr`/autoadj/port learning 规则，或明确首期要求对端地址固定/禁用 autoadj）、丢弃非法/截断/超长包并计数、仅对校验通过的 RTP 做头改写；明确 packet pool 引用计数/所有权直到 `sendto/sendmmsg` 返回或进入重试队列；明确 fd 关闭必须发生在 lane barrier/ack 之后且 fd 复用使用 generation；给出 leg/route/packet 的完整 refcount 与关闭顺序，禁止在锁内等待 lane ack 的路径（见 F-04/F-10）。还要定义丢包/队列满/错误统计并暴露到指标。

### F-14 [HIGH] 基准与硬验收判据存在不可证伪/物理不可达风险，且未覆盖快路径之外但生产必有的负载

- **证据**：文档 §6 要求 `cpu_us_per_pkt(new) <= legacy-ticking/10` 且 `<= legacy-no-tick/10`；§5 阶段 0 才建基准；§2 排除 SRTP/DTLS/ICE/RTCP-MUX/转码/录音，§6 主场景仅 G.711 双向 relay，另 §6.4 要求 `relay+record` 同等目标。
  仓库已有评审 `docs/review/performance.md:38-54` 指出旧 no-tick 基线约 12.8 µs/pkt、pump 约 19-20 µs/pkt，且旧 pump 存在多拷贝/锁/每包 pipe wake；新设计消除会话线程交接后，剩余成本至少包含内核收包 syscall、用户态拷贝/池管理、RTP 头改写、转发 syscall/批量 syscall、控制事件与统计更新。要求 new <= 1.28 µs/pkt（相对 no-tick 10x）在普通 Linux 上即使批量 `recvmmsg/sendmmsg` 也需极强假设；macOS kqueue 无 `recvmmsg/sendmmsg` 更困难。`relay+record` 还要在同样预算内完成录音拷贝/写文件，10x 目标与无录音相同本身需要论证。同时当前基准要求“真实 session/bridge/RTP/socket”，但主场景未包含 RTCP（真实 SIP 呼叫通常协商启用 RTCP 并周期性发 SR/RR）、DTMF、hangup/churn 控制事件，可能高估 fast path 收益。
- **触发/影响**：如果验收标准先写死为两个基线都 10x，可能迫使团队裁剪正确功能或把测量口径做窄（比如不生成 RTCP、不检查事件、不统计）；若最终达不到，阶段 1/2 无法通过，且没有中间可接受指标。反之若只相对 ticking 基线达标，会掩盖相对 no-tick 的退步（文档自己也承认真实 legacy no-tick 是已有能力）。
- **建议**：阶段 0 基准必须先于实现冻结：真实会包含 SIP 建桥、正常 RTCP 开启、DTMF/事件、hangup/churn 的负载；同时给出可分解成本预算（syscall/pkt、拷贝/pkt、lane CPU、控制面 CPU、会话线程 CPU），并把硬判据改为分层的、可解释的目标（例如先证明相对两个 legacy 基线的显著改进与无回归，再根据实测物理下限设定 10x 的可达范围；或者明确 10x 仅针对“会话交接/CPU 总成本中可消除部分”并同时报告绝对 µs/pkt）。`relay+record` 目标最好单独给出，不与无录音共用不可达的同一硬阈值。

### F-15 [MEDIUM] lane 公平性、批处理/排空策略与过载行为缺失

- **证据**：文档 §3.1 提出 Linux `recvmmsg` 16-32 包/批、macOS `recvmsg` 循环到 EAGAIN、每轮 `poll` 批量收多腿；没有 per-fd 配额、pollset 事件预算、每 lane leg 上限、过载丢包/限速策略。现有 pump 已有 `SWITCH_RTP_PUMP_POLLSET_SIZE=1024` 单次事件上限（`src/switch_rtp_pump.c:56`）以及 `recvmsg` 循环到 EAGAIN（`:327-340`）；单条活跃腿突发/延迟 NIC 聚包会长时间占用 thread，在 kqueue 路径尤其明显。
- **触发/影响**：5000 路或某条腿异常突发（重传风暴/攻击）会拖慢同 lane 所有其他腿，Latency p99/p999 恶化；batch 过大增加延迟，过小增加 CPU；缺流控时 packet pool 耗尽/队列满行为未定义。
- **建议**：设计每 fd/每轮 recv 配额（如最多 N 包后回到 poll）、每 lane 事件配额与轮转公平策略、过载丢包/降级指标与日志；定义 single-lane 与多 lane 的扩展规则和测试（含单个 busy leg 与 5000 空闲腿混合场景）。

### F-16 [MEDIUM] “热路径无锁/无每包原子 RMW”与一致性快照/跨 lane SPSC/统计发布之间存在概念冲突，需明确内存模型

- **证据**：文档 §2/§3.1 要求“热路径无锁、无每包原子 RMW、无每包跨线程唤醒”，同时 §3.1 又说跨 lane 使用 SPSC TX 队列、§3.2 说控制面用 mailbox 或 RCU/epoch、§3.1 说统计/seq/ts 偏移在 lane 本地更新、控制面读快照。
  SPSC 队列至少需要生产者/消费者的原子 load/store（或依赖单向缓存一致性但 C 标准下仍需 acquire/release）；per-leg 快照若被控制线程并发读取，需要 seqlock/double-buffer/原子版本或“lane 在控制 checkpoint 写快照”，否则会出现 seq/ts/stats 撕裂读取；同时 `switch_rtp_t` 现有字段被 legacy 路径按 mutex 保护，迁移期需要内存屏障/锁跨越。
- **建议**：在设计文档中写明每个共享数据的唯一写者/读者、同步原语（原子操作/内存序/快照协议/allocation/free 的 RCU 或 generation），区分“每包关键路径”和“每控制事件/快照路径”的原子代价；不要以“无每包原子 RMW”作为绝对承诺，而应给出可验证的缓存行/原子操作清单和基准验证方式。

### F-17 [MEDIUM] 可移植性、系统调用实现与现有 APR 生态的集成边界不清

- **证据**：文档 §4 提出 Unix 直接 epoll/kqueue 抽象、Linux `recvmmsg/sendmmsg`、macOS kqueue+`recvmsg`；现有 RTP/pump 基于 APR/`switch_pollset`/`switch_socket_fd_get`（`src/switch_rtp_pump.c:152-220,500-620`），且 pump 的 `switch_pollfd_t`/APR pollset 生命周期、socket 阻塞模式、fd 提取都需要与 `switch_rtp`/`switch_socket` 交互。设计未说明 Windows（文档说继续搁置，但代码仍要能编译/不破坏非 Unix 构建）、其他 POSIX/BSD 平台、APR 事件回调/关闭顺序以及头文件是否私有/导出（`switch_media_plane` 作为核心模块新增源文件还需要 Makefile.am/configure 变更与测试挂钩）。
- **建议**：明确首期支持矩阵（例如 Linux+macOS 仅优化路径，其他平台关闭配置并走 legacy，构建仍通过）；说明与 `switch_socket`/`switch_pollset` 的 fd 所有权、阻塞模式切换、socket 销毁和信号处理（`EINTR`/`SIGPIPE`/`MSG_TRUNC`）、epoll/kqueue 错误处理；在 §4 增补构建集成文件清单、公开/私有头边界和 ABI/符号可见性。

### F-18 [MEDIUM] 事件/可见性/统计语义等价性没有清单化（heartbeat、callstate、bridge display、stats 字段）

- **证据**：除 F-03 外，`switch_core_session_read_frame()` 还负责：首次成功读帧时 `CCS_UNHELD -> CCS_ACTIVE`（`src/switch_core_io.c:950-960`）；`track_duration` 的 `SWITCH_EVENT_SESSION_HEARTBEAT` 和 `read_frame_count` 递减（`:150-180`）；`switch_channel_media_ack`/bridge display 呼叫更新（`src/switch_ivr_bridge.c:775`）；`switch_core_session_dequeue_event` 把事件传给 `input_callback`/对端 session（`:717-735`）；`switch_core_media_read_frame()` 的 RTCP 事件字段依赖 `engine->read_frame.timestamp/rate`（`src/switch_core_media.c:2982-3060`）；`switch_rtp_sync_stats()`/`do_mos` 等。`switch_core_media_set_stats()` 输出的字段（`in_flaws`、jitter min/max variance/loss rate/burst rate、MOS 等）在绕过 `rtp_common_read`/`check_jitter`/`rtcp_stats` 后不会自然获得。
- **触发/影响**：依赖这些事件/字段的 CDR、监控、bridge API、`uuid_dump`、`show channels`、`switch_rtp` 质量统计会静默缺失或与 legacy 不一致；测试仅比对 RTP payload 会漏掉这些语义回归。
- **建议**：在阶段 2 之前建立“会话/媒体语义等价清单”，逐项列出必须保持的事件、状态、统计字段、回调顺序和触发时机；lane 只维护必要原始计数并在控制快照时生成等价 `switch_rtp_stats_t`，或明确不可等价项并在 eligibility 中排除（而不是默默改变）。

### F-19 [LOW] 文档配置与术语存在不一致/未定义项

- **证据**：§4 `rtp-dataplane=off|relay|auto` 中 `auto` 的判定规则未定义；`rtp-dataplane-threads=auto|N` 的 `auto` 算法（按 CPU/活跃 leg/pps）未定义；新增配置与现有 `rtp-pump-*`（`src/switch_core.c:2359-2377`）的命名/默认/交互未说明；§4 声称 `switch_media_plane.c` 为非 loadable 核心模块但未列 `Makefile.am`/`configure.ac`/`switch_core.c` 初始化点；§2 “同 codec payload 零拷贝”与 §6 “验证输出包与 legacy 的 payload/header/DTMF/RTCP 一致性”未说明若两者语义不一致以谁为准。
- **建议**：明确 `auto` 判定表、配置优先级（`rtp-dataplane` 与旧 pump 互斥规则、默认 off/rollout）、构建接入清单和语义基准（以 legacy 行为为 oracle，或明确列出允许差异）。

### F-20 [INFO] 方案方向与阶段划分的正向点

- 文档正确识别了现有 pump 的主要成本（ring/锁/condvar/每包唤醒），并把热路径目标从“优化 pump”提升为“lane 内完成 RTP 转发”，方向符合现有 `proxy_media` fast pass 的可行性；配置默认 off、保留 legacy fallback、要求 production-faithful 基准和 oracle、明确非目标，都是可评审和可控的工程策略。主要问题集中在**控制面/媒体语义契约未冻结**以及**leg/route 生命周期与边界条件未落地**，不是方向性错误。

---

## Verdict

**ACCEPT WITH CHANGES**

方案可以作为后续实现的设计起点，但当前文档不能直接进入 lane 数据面核心实现：先补齐首期接口与不变量，否则无法证明 fast relay 不会破坏 FreeSWITCH 现有的桥接/控制/DTMF/RTCP/统计/录音/重协商语义。

## 首期必经设计修改（按优先级）

1. **定义会话控制等待与唤醒契约**：新增/明确 per-session 媒体控制等待 API（或等价机制），把 session message/event/private-event、channel state/hangup/kill_channel、DTMF、lane 控制事件、定时器全部接入唤醒；把 `audio_bridge_thread` 改成事件/定时驱动循环，逐项映射原 `read_frame` 循环中的控制副作用（F-01、F-08、F-18）。
2. **冻结 bridge pair 路由模型**：引入 pair/route 对象和 A->B、B->A 的完整变换表（SSRC/seq/ts/PT/marker/CSRC/RTP extension），定义 pair 建立/拆除/迁移/transfer/rebridge 生命周期（F-05）。
3. **冻结 leg 状态机和所有权**：给出 `UNATTACHED/QUIESCE/FAST_RELAY/FALLBACK` 全状态图、触发/验收/超时/失败语义、leg/route/fd/packet 的 refcount 与 generation、与旧 `rtp-pump-*` 的互斥与关闭顺序；明确 `switch_rtp_t` 字段哪些归 lane 独占、哪些通过快照/控制邮箱访问；禁止锁内阻塞等 ack（F-04、F-09、F-13）。
4. **写入媒体语义等价矩阵**：明确并冻结 DTMF（入向解析/转发/事件/出向发送/PT 映射）、RTCP（入向事件、SR/RR 生成、RTCP socket 处理、RTCP-MUX 排除）、media_timeout/hold timeout/`execute_on_media_timeout`、`max_missed_packets`、CNG/marker、jitter buffer/PLC、AUTOADJ/源地址校验、stats/CDR/`uuid_dump`/heartbeat/callstate 的归属与接口（F-02、F-03、F-06、F-18）。
5. **冻结 eligibility allowlist/denylist 与判定时机**：把“same codec”定义为可验证的 impl/rate/ptime/channels/fmtp/PT 条件；覆盖 jitter buffer、media bug、录音、proxy_media、CF_HOLD/CF_SUSPEND/pause、VAD、CNG、RTP bugs、ICE/DTLS/SRTP/RTCP-MUX、video/text、非 RTP endpoint、应用注入等；明确建桥前/运行中重检和 fail-closed 回退（F-06、F-11）。
6. **为所有媒体语义接管入口加同步回退钩子**：`switch_core_media_bug_add/remove/pause/resume/transfer`、录音/播放/注入/出向 DTMF、`switch_core_media_write_frame`/`switch_core_session_write_frame`、re-INVITE/codec/interval/remote_addr/smode/hold/transfer/rebridge 变更；明确 quiesce 完成前不返回成功、音频丢帧/补齐策略和事件顺序（F-07、F-10）。
7. **补充 lane/缓冲/队列接口和不变量**：packet pool 生命周期、`sendmsg/sendmmsg` 部分发送/重试/回收、跨 lane SPSC 容量/背压/丢包/保序、快照一致性（seqlock/double-buffer/checkpoint）、控制邮箱与 lane 错误处理；首期确定同 lane 迁移或跨 lane 一等支持（F-12、F-13、F-16、F-15）。
8. **补齐可落地的接口/构建/配置清单**：`switch_media_plane.h` 与 pvt 头 API、核心初始化/关闭、`Makefile.am`/`configure.ac` 接入、`rtp-dataplane` 与 `rtp-pump-*` 配置优先级和 `auto` 规则、平台 fallback（F-17、F-19）。
9. **先建并冻结 production-faithful 基准与 oracle**：覆盖真实 SIP bridge、正常 RTCP、DTMF、hangup/churn、媒体 bug 回退；成本分解到 syscall/拷贝/lane/会话线程；重新评估相对 no-tick 和 ticking 的 10x 目标以及 `relay+record` 同等目标的可达性，避免先写死物理不可达或口径过窄的判据（F-14）。
10. **阶段 1/2 增加语义回归门禁**：除 payload/header oracle 外，加入 DTMF 事件与转发、RTCP SR/RR 统计与 `RECV_RTCP_MESSAGE/SEND_RTCP_MESSAGE`、media timeout/hold timeout/`execute_on_media_timeout`、录音/媒体 bug 回退、re-INVITE/hold/transfer/rebridge churn、5000 腿内存/fd/延迟分位数和 ASAN/UAF 测试。

---

## 第二轮复核（v2）

复核对象：`docs/review/media-dataplane/redesign.md` v2。结论按第一轮 F-01..F-19 逐条判定，并列出 v2 新引入的歧义/矛盾。

### F-01..F-19 关闭状态

| 编号 | 状态 | 复核说明 |
| --- | --- | --- |
| F-01 会话控制等待/唤醒契约 | **部分关闭** | §3.3 已定义 `FAST_RELAY` 下的统一 wait 接口、控制事件队列/定时器/会话消息/挂起/结束事件，§7 将 `switch_channel.c`/`switch_core_session.c` 纳入集成点，核心方向关闭。仍未定义具体 wake source 绑定（`switch_core_session_queue_message`、`queue_private_event`、`switch_channel_queue_dtmf`、`set_state`/`hangup`/`kill_channel` 如何唤醒新等待）、定时精度/实现、以及从现有 legacy `read_frame` 阻塞循环切到 `FAST_RELAY` wait 的转换协议；§3.3 的“等价清单”仍是要求而非设计。 |
| F-02 DTMF/CN 首期排除 | **部分关闭（首期主风险已关闭）** | §2.1/§5.2 明确首期强制排除 `recv_te/te`、`cng_pt/AUTO_CNG`、带内 DTMF、DTMF 注入/回调，阶段 2 再设计 lane 单写者，已消除“如需要”漏洞。仍需补齐：运行时动态 `send_dtmf`/注入/RFC2833 发送与 `bridge_filter_dtmf`/`bridge_terminate_key`/`PASS_RFC2833` 等具体变量/API 的 eligibility 检查；以及快路径收到不符合协商的意外 telephone-event/未知 PT 时，是丢弃计数还是先上报并触发降级，避免过渡窗口吞键。 |
| F-03 RTCP/统计/超时归属 | **部分关闭** | §5.3 已给出 lane 维护原始入向统计/成功发送统计、版本化快照、会话定时生成 SR/RR、RTCP 事件队列、`max_missed_packets`/`last_activity`/挂机原因方向，较 v1 大幅改善。缺口：① RR 统计写成“由 lane 维护**或**若难以等价则把需要 RR 统计的流排除在快路径外”，后者会让启用正常 RTCP 的普通呼叫失去快路径，必须二选一并验证；② §4 的 ownership 表未列出 `rtcp_sock_input/rtcp_sock_output`（lane 收 RTCP 时谁 poll/谁转发/谁发送需明确）；③ `execute_on_media_timeout` 未提及；④ 每会话固定 20ms/100ms 定时器见 N-02；⑤ `switch_rtp_stats_t` 完整字段/MOS/`rtcp_stats` 等价尚未清单化。 |
| F-04 eligibility/leg 生命周期/所有权/旧 pump 互斥 | **部分关闭** | §2.1 默认 deny 白名单、§3.3 状态机与 pair 原子切换、§4 `SOCKET_SESSION_OWNED ↔ SOCKET_LANE_OWNED`/generation/lane 独占 leg 对象/字段 ownership 表、§7 配置互斥均大幅补齐。仍未具体化：进入 `FAST_RELAY` 前如何唤醒并排空已有 legacy `read_frame`/`write_frame` 读者写者（`READ_INC/WRITE_INC`/`switch_rtp_break`/pump pop）、quiesce 超时/强制丢弃的精确时序、以及双会话线程 pair 原子切换的锁/屏障协议；仅声明“session/lane 不得互等对方持有的锁”还不足以证明不会死锁。 |
| F-05 bridge pair 模型 | **部分关闭** | §3.3 已增加 pair 对象、双向 route、pair 原子切换、无 half-relay、pair 级 quiesce 拆除顺序，关闭 v1 的模型缺失。仍缺：谁在哪个线程/对象上协调两腿同时到达 `route_add`（“两个会话线程不互相阻塞等待”与“pair 原子切换”之间没有协议）；现有两腿分别阻塞在 `read_frame` 时如何同时退出到 `FAST_RELAY` wait；transfer/rebridge 时 pair 重建与旧 pair 拆除的先后。 |
| F-06 同 codec 语义/参考模型 | **部分关闭** | §2.1/§5.1 已限定 PCMU/PCMA、同 clock/framing/PT/ptime、排除 CSRC/扩展/Padding/jitter/PLC、定义 SSRC/seq/ts/PT/marker 映射方向和 oracle，消除了大部分语义漂移。仍存在：① seq 发送失败规则与真实 proxy_media 代码矛盾（见 N-01）；② “timestamp 保持/偏移固定”未给固定偏移值/公式，与 oracle 如何判定未冻结；③ `proxy_media` 与普通 non-proxy bridge 的参考语义混用（见 N-07）。 |
| F-07 media bug/录音回退 | **部分关闭** | §2.1/§7/§8/§10 已明确首期排除 `session->bugs`/录音并在 `switch_core_media_bug.c` 加同步 quiesce 钩子，动态增删纳入 oracle。仍缺：在 `switch_core_media_bug_add()` 的 `SWITCH_ABC_TYPE_INIT` 回调和挂链之前还是之后完成降级、调用方线程与 lane ack 的锁顺序、失败时如何回滚 bug 创建，以及 pause/resume/remove/transfer/flush 的同步语义；§8 仅规定“首包处理前降级”，不足以覆盖 callback 已在 INIT 内开始的竞态。 |
| F-08 帧计数/定时驱动功能 | **部分关闭** | §3.3/§5.3 保留 answer timeout、private event、消息解析、挂机/Cause/CDR/统计，并把超时放入定时器。仍未覆盖 v1 点名的非事件语义：`DEFAULT_LEAD_FRAMES`（`switch_ivr_bridge.c:33,558,611`）触发的 `bridge_pre_execute_app`/`api_on_bridge_start`、`switch_channel_media_ack`/`switch_ivr_bridge_display`、`bypass_media_after_bridge`/`CF_BYPASS_MEDIA_AFTER_BRIDGE`、`bridge_generate_comfort_noise`、`CF_ACCEPT_CNG`（虽在 §2.1 排除 CN，但需确认对应变量也排除）；这些也没有明确列入 eligibility 或定时替代方案。 |
| F-09 写路径副作用/端点抽象 | **部分关闭** | §2.1 已排除录音/播放/注入/IVR/会议/应用媒体钩子，§4 定义主要 RTP 字段 ownership。仍缺：`switch_core_media_write_frame()` 的媒体方向检查（`RECVONLY/INACTIVE` 不写，`SENDONLY/SENDRECV` 语义）、`timestamp_send`/write stats、`write_frame` event hooks、`write_fb`/分片 ptime 写线程、`switch_core_session_passthru()`；以及首期是否只支持 `mod_sofia`/有 `switch_rtp` 的端点未写成明确谓词（`mod_verto`/loopback/自定义 endpoint 可能无 RTP 或写语义不同）。 |
| F-10 re-INVITE/hold/transfer/rebridge 转换 | **部分关闭** | §2.1 运行时同步降级、§5.1 route_remove 快照交接、§10 对抗 oracle 均已覆盖这些场景，方向关闭。仍缺：同步降级由 sofia/API/会话哪个线程发起、如何在 lane ack 期间不持 session 锁阻塞/不死锁；以及降级后**何时/是否重新进入 `FAST_RELAY`**没有规则（见 N-04/N-05），否则一次 session-timer re-INVITE 后该呼叫永久 legacy。 |
| F-11 eligibility 谓词与判定时机 | **部分关闭** | §2.1 比 v1 具体很多，且 default deny/运行时触发。仍需补精确谓词清单：`rtp_session->jb/vb`、`CF_JITTERBUFFER/CF_JITTERBUFFER_PLC/CF_CNG_PLC`、`CF_BYPASS_MEDIA_AFTER_BRIDGE`、`CF_AUDIO_PAUSE_READ/WRITE`、`CF_HOLD`、`CF_BRIDGE_NOWRITE` 已列部分、VAD/`SWITCH_RTP_FLAG_VAD`、NACK、`BYTESWAP`、`DETECT_SSRC`、`AUTOFLUSH/STICKY_FLUSH`、`RAW_WRITE`/TEXT、`bridge_filter_dtmf`/`bridge_terminate_key`/`bridge_generate_comfort_noise`/`bridge_pre_execute_app`、`media_timeout`/`execute_on_media_timeout` 是否允许、以及非 RTP/自定义 endpoint；以及判定函数/调用点（建桥前/媒体 ready 后/每次变更）和 fallback 后重检。 |
| F-12 同 lane pair/跨 lane | **已关闭（首期范围）** | §3.1 明确首期只支持同一 lane 内 pair，不做跨 lane SPSC/MPSC、不做活跃 leg 迁移，无法同 lane 时整对 legacy，并加入 lane 最大 leg/过载策略；首期复杂度风险已按建议收敛。仍建议补一句：RTP 对象/leg 是在建桥时而非呼叫早期注册到 lane，以及 lane 容量预留/回滚如何保证 pair 原子性。 |
| F-13 安全/生命周期/buffer/fd | **部分关闭** | §4/§10 已补唯一 socket 所有者、generation 防 ABA、lane 独占 leg/route 对象、事件值拷贝不带指针、lane 不取 session 锁、释放顺序与 fuzz/ASAN；§3.2.3/§5.1 已规定源地址固定、不合法包丢弃。仍缺：`rtcp_sock_input/rtcp_sock_output` 等 RTCP fd 的 ownership/关闭顺序；leg 对象 lane 独占而 session 持有 handle 时，如何防止 session 侧既有 `switch_rtp_t` 调用（`switch_rtp_ready/get_stats/set_remote_address`）绕过所有权；packet pool 回收在 `recvmmsg` 批量/部分错误路径的明确引用计数。 |
| F-14 基准/硬验收 | **部分关闭** | §9 增加路径证明、真实 session/bridge/socket、sender 进程隔离/pps 校验、动态端口、三基线、Phase 0 平台校准与 Owner 决策，已修正 v1 的“先写死不可达阈值”和简化模型问题。仍应明确：主负载是否开启周期性 RTCP（§9.2 仅说 RTCP 不计入 packet 分母，需保证 RTCP CPU 被计入或单独报告）；`legacy-ticking`/`no-tick` 与新路径的 CPU 口径在 lane/定时器实现确定后再冻结；`relay+record` 阶段 3 同等目标的可达性仍未论证。 |
| F-15 lane 公平性/批量/过载 | **部分关闭** | §3.2/§6 已定默认 `batch=1`、macOS 不循环到 EAGAIN、每轮每 fd 包数上限、lane 最大 leg/pool/队列配额、过载丢弃计数、无跨 fd sendmmsg 热路径。仍缺：每条 busy leg 的具体配额/轮转算法，以及 lane 控制邮箱在持续 RX flood 下与数据 RX 的公平性（防止 quiesce/teardown/route_remove 命令被数据包饿死，影响 F-04/F-05 的有限时间 ack 保证）。 |
| F-16 内存模型/无锁声明 | **部分关闭** | §3.2.6/§4/§5.3/§5.4 已明确单写者、版本化快照 seqlock/双缓冲、lane-local 状态、控制邮箱 MPSC、事件值拷贝，且首期去掉跨 lane SPSC，v1 的主要矛盾已解决。仍需写清 MPSC 邮箱和快照 seqlock 的原子操作/内存序实现与失败重试，并修正 §4 对“§6 快照”的章节引用（快照实际在 §5.3/§5.4）。 |
| F-17 可移植性/APR 集成 | **部分关闭** | §3.1/§7 明确 Unix 直接 epoll/kqueue、平台代码落点及 Windows/IOCP 首期不做。仍缺：非 Linux/macOS Unix/Windows 编译回退策略、与 `switch_socket`/APR fd 包装和 `switch_pollset` 的共存/关闭边界，以及见 N-03 的非阻塞 socket 模式在回退时的恢复规则。 |
| F-18 事件/统计等价清单 | **部分关闭** | §3.3/§5.3/§10 已要求等价清单、快照统计、挂机原因映射并纳入 oracle。但 `track_duration` 的 `SWITCH_EVENT_SESSION_HEARTBEAT`/`read_frame_count`（`src/switch_core_io.c:150-180`）、首次读帧置 `CCS_ACTIVE`、`switch_channel_media_ack`/bridge display、`execute_on_media_timeout` 分支、`switch_rtp_get_stats()`/`do_mos` 的具体等价状态仍未列成表；RTCP `RECV_RTCP_MESSAGE` 与 `fire_rtcp_events` 的边界也未说明。 |
| F-19 配置/术语/文档一致性 | **部分关闭** | §7 补充配置项、默认 off 与旧 `rtp-pump-*` 互斥校验；但 `rtp-dataplane=auto` 的触发/回退规则、`threads=auto` 的确定算法、`rtp-dataplane-max-legs-per-lane` 默认值仍未定义；§3.2.6 提到首期排除的 DTMF/CN 状态由 lane 写、§5.3 与 §2.1 对 RTCP event 的措辞需统一。 |

### v2 新引入的矛盾/需要新增关闭项

#### N-01 [HIGH] `sendto` 失败“不消耗 seq”与真实 `proxy_media` 代码矛盾

- **证据**：v2 §3.2.5 称“会话线程不分配新 seq，不递增发送统计……不重试、不阻塞”，§5.1 称“seq：输出独立单调计数器，仅在实际成功 `sendto` 的 RTP 上推进；发送失败/丢弃不消耗 seq（与 legacy 发送失败回滚一致）”。
  但当前 `proxy_media` 快速路径在发送前就执行 `send_msg->header.seq = htons(++rtp_session->seq);`，随后 `switch_rtp_pump_tx_send()`/`switch_socket_sendto()` 失败直接 `return -1 * status`，**没有回滚 seq**（`src/switch_rtp.c:10075-10110`）。只有 `switch_rtp_write_manual()` 路径有 `rtp_session->seq--`（`:10257-10290`）。另外发送失败时 legacy proxy 路径也不会更新 `stats.outbound`，但 seq 已消耗。
- **影响**：如果 oracle 以真实 `proxy_media` 行为为基准，快路径“失败不消耗 seq”会产生不同的后续 seq 序列，或需人工改 oracle；如果快路径按 legacy 消耗 seq，则违背 v2 明文和 §10 的“失败不丢/seq 无间隙”类断言。该规则必须先确定并写入映射表与 oracle。
- **建议**：明确以 `proxy_media` 代码为唯一参考：要么首期接受“发送失败也消耗 seq”（并修正文档及统计/错误断言），要么明确声明修复/改变 legacy 参考语义并经 Owner 同意；同时定义 `sendto` 返回错误时 `stats.outbound` 与 `last_activity` 的更新规则，确保 oracle 可逐包比对。

#### N-02 [HIGH] 会话线程固定周期 20ms/100ms 定时器会重新引入 ticking 成本，与 10x/no-tick 目标冲突

- **证据**：v2 §5.3 规定“会话定时器按固定周期（如 20ms/100ms，按 legacy 语义）检查超时、`max_missed_packets`……”；§9.3 又要求相对 `legacy-no-tick` 也达到 10x。2000 legs 若每腿独立 20ms 定时器，即 100k 次/秒会话线程唤醒/定时器处理，恰好接近/重现 legacy-ticking 的主要空闲与调度开销，且与 §1“会话线程退出每包媒体路径”、§9.1 的 idle CPU 目标矛盾。
- **影响**：基准可能显示 CPU 从“每包会话唤醒”转成“固定 tick 会话唤醒”，no-tick 10x 判据难以成立；短 ptime/timer 精度变化还会影响 `max_missed_packets` 与 media_timeout 触发时刻。
- **建议**：设计共享的定时器机制（全局/每 lane timer wheel、最早 deadline 调度、按需唤醒），或把超时检测下沉到 lane 的事件/到期检查；明确每个 timeout 的精度要求和 `max_missed_packets` 在无每包 tick 情况下的等价算法（按时间/序列窗口统计），并把定时器 CPU 纳入基准分解。

#### N-03 [HIGH] RTCP socket ownership、RECV_RTCP_MESSAGE 与 `fire_rtcp_events` 范围矛盾

- **证据**：v2 §4 的 ownership 表只写 `sock_input/sock_output`，未覆盖 `rtcp_sock_input/rtcp_sock_output`；§5.3 又说非 RTCP-MUX 的 RTCP 接收由 lane 转发到会话事件队列，SR/RR 由会话线程定时生成；§2.1 排除 `fire_rtcp_events`，§5.3 排除 RTCP events，但 §5.4 又要求事件队列区分 RTCP 优先级。代码中 `fire_rtcp_events` 只控制出向 `SWITCH_EVENT_SEND_RTCP_MESSAGE`（`src/switch_core_media.c:8619-8623`、`src/switch_rtp.c:2880-2881`），而入向 `switch_rtcp_zerocopy_read_frame()` 触发的 `SWITCH_EVENT_RECV_RTCP_MESSAGE` 在 `switch_core_media_read_frame()` 中不是由该变量关闭的（`src/switch_core_media.c:2982-3060`）。
- **影响**：快路径下若未明确 RTCP fd 归 lane 所有，session 侧 legacy 读路径/定时器可能并发读 RTCP 或关闭 fd；`fire_rtcp_events=1` 的通话被排除后是否还允许 `RECV_RTCP_MESSAGE` 事件不明，oracle 无法确定 RTCP 包是否应产生事件；若 RR 统计“难以等价则排除”，正常启用 RTCP 的呼叫可能无法进入快路径。
- **建议**：在 §4 ownership 表增加 `rtcp_sock_input/rtcp_sock_output`（及独立 RTCP fd 的 poll/转发/关闭顺序）；在 §5.3 明确 RECV_RTCP_MESSAGE/SEND_RTCP_MESSAGE 是否触发、由谁构造事件字段（`last_rtp_timestamp/rate` 来自快照）；明确 RR 统计为首期必做还是把相关流排除（并评估对主场景/基准的影响）。

#### N-04 [HIGH] re-INVITE/hold/transfer 降级后没有重新进入 `FAST_RELAY` 的规则

- **证据**：v2 §2.1 将 re-INVITE、PT/codec/ptime 变化、hold/transfer、源地址/端口替换列为“立即通过同步 quiesce 钩子降级 legacy”；§3.3 只定义 `LEGACY -> FAST_RELAY` 于建桥时 pair 原子接入。没有定义降级后在一次 re-INVITE 完成、hold 解除或 transfer/rebridge 完成后是否重新判定并回到快路径，也没有重新建立 pair/route 的流程。
- **影响**：实际 SIP 呼叫大量存在 session-timer re-INVITE、周期性 offer/answer、hold/unhold；如果每次触发送永久降级，长通话在第一次 re-INVITE 后就永远走 legacy，快路径覆盖率/收益与生产场景脱节；如果打算重新进入，又会遇到与 F-04/F-05 相同的 quiesce/双线程屏障问题，目前无设计。
- **建议**：明确策略：首期可明确“降级后本 call 不再重新进入”并把这个行为写进 benchmark/churn 预期；若要求恢复，则定义 re-eligibility 触发点（媒体重新 ready/answer 后）、pair 重建与 route_add 协议，并加入 re-INVITE/hold/unhold/transfer 后吞吐与正确性测试。

#### N-05 [MEDIUM] fallback 后 socket 非阻塞模式恢复未定义

- **证据**：v2 §3.2.5 规定 lane 把 socket 设为非阻塞并处理 `EAGAIN/ENOBUFS`；但 §3.3/§4 只规定 socket ownership 切换和关闭，没有规定 `SOCKET_LANE_OWNED -> SOCKET_SESSION_OWNED` 时是否恢复 `SWITCH_SO_NONBLOCK` 的原始状态。现有 `proxy_media`/`switch_rtp_write_raw()` 的 legacy 发送依赖阻塞语义（`EAGAIN` 会被当成发送失败并回滚/报错），且 `sock_output` 在同地址族时与 `sock_input` 为同一 fd（`src/switch_rtp.c:414-417`，性能评审 P5 已指出旧 pump detach 未恢复）。
- **建议**：在 ownership 状态机中记录并恢复 socket 阻塞模式（detach/park 时恢复为会话拥有的原始模式，重新 attach 时再切换）；定义恢复失败处理，并加入 fallback 后持续发送/高负载测试。

#### N-06 [HIGH] `proxy_media` 参考模型与普通 non-proxy bridge 的 eligibility 边界仍不清晰

- **证据**：v2 §2.1 一方面说“现有 `proxy_media` 同 codec relay 参考语义可覆盖（不启用 jitter buffer/PLC）；非 proxy_media 普通 bridge 若需要 jitter/decode/frame 重定时，首期走 legacy”，§5.1 又冻结映射参考为 `proxy_media`。但普通 non-proxy 同 codec bridge 在不启用 jitter buffer 时，legacy 仍走 `switch_core_session_read_frame()`/`switch_core_session_write_frame()` 的编码帧路径（`src/switch_core_media.c:15859-16200`、`src/switch_core_io.c:67-960`），其 `rtp_common_write()` 会按写时钟生成 timestamp/seq，不一定等同于 `proxy_media` 的“timestamp 原样/固定偏移、seq 独立递增”语义。
- **影响**：实现者和 benchmark 无法确定普通非代理同 codec G.711 bridge 是否属于首期 fast path；若进入，oracle 应以哪条 legacy 路径为基准存在分歧；若排除，主 benchmark 必须使用 `proxy_media` 场景，不能把普通 bridge 的收益混为一谈。
- **建议**：首期明确二选一：只允许 `SWITCH_RTP_FLAG_PROXY_MEDIA`/`CF_PROXY_MEDIA` 通话进入 `FAST_RELAY`（最快、语义最可证伪）；或明确支持 non-proxy 同 codec 并定义其独立 oracle 与 timestamp/seq 重定时规则；在 §2.1/§5.1/§9 中统一写明。

#### N-07 [MEDIUM] `rtp-dataplane=auto` 及重入/定时/配置交叉引用仍有一致性小缺口

- **证据**：v2 §7 配置列出 `rtp-dataplane=off|relay|auto`，未定义 `auto` 是否等同 `relay` 或按平台/eligibility 自动启用；§4 称跨线程读写走“§6 的快照”，实际版本化快照定义在 §5.3/§5.4；§3.2.6 写“DTMF/CN 状态只由 lane 写”与 §2.1/§5.2 首期排除 DTMF/CN 的边界应标明是阶段 2 约束；§5.3 的“RTCP 事件队列”与 §2.1 排除 `fire_rtcp_events`/RTCP events 需明确区分接收控制包与事件发出。
- **建议**：补齐 `auto` 语义、章节交叉引用与首期/阶段 2 术语边界，避免实现者按相反要求编码。

### 第二轮结论

**Verdict：ACCEPT WITH CHANGES**

v2 已经关闭了第一轮最核心的架构缺口：默认 deny 的 eligibility、pair 对象与首期同 lane 约束、所有权/generation、版本化快照与媒体语义边界、DTMF/CN 首期强制 legacy、录音/bug 同步降级钩子、生产基准路径证明等都已明确，方案整体从“方向正确但不可落地”进入“需要把契约细节冻结后可实施”的状态。

但在进入阶段 1 编码前，仍必须完成以下修改：

1. 修正 N-01（发送失败 seq 语义与 `proxy_media` 真实代码一致），并冻结 §5.1 的完整映射公式/表；
2. 解决 N-02（共享 timer wheel/按需调度，避免每会话 20ms tick 重现 ticking CPU，明确 `max_missed_packets`/media_timeout 等价算法）；
3. 补齐 N-03（RTCP fd ownership、RECV/SEND_RTCP_MESSAGE 边界、RR 统计是否必做）；
4. 明确 N-04（re-INVITE/hold/transfer 降级后是否重入 `FAST_RELAY`）与 N-05（fallback 恢复 socket 阻塞模式）；
5. 明确 N-06（首期是否仅支持 `proxy_media` 或给出普通 non-proxy bridge 的独立参考模型）；
6. 补全 F-01/F-05/F-08/F-11/F-18 的剩余实现契约：从 legacy `read_frame` 切换到 `FAST_RELAY` wait 的双线程转换协议、具体 wake source 清单、`DEFAULT_LEAD_FRAMES`/media_ack/bypass/comfort noise 的排除或定时替代、完整 eligibility 检查字段、事件/统计等价清单（含 heartbeat/CCS_ACTIVE/`execute_on_media_timeout`）。
7. 在阶段 0/1 门禁中保留 N-02/N-06 对基准的影响评估，确认主场景（含 RTCP）与目标阈值可达性后再冻结实现。

---

## 第三轮聚焦复审（v3）

复核对象：`docs/review/media-dataplane/redesign-v3.md`（冲突处以 v3 为准）与 `docs/review/media-dataplane/stage0-report.md`。仅做架构聚焦复审。

### 1. 第二轮 N-01..N-07 关闭状态

| 项 | 状态 | 说明 |
| --- | --- | --- |
| N-01 发送失败 seq 语义 | **已关闭** | v3 §2 明确按 legacy proxy 行为：发送前递增 seq，`sendto` 失败不回滚，丢弃不额外造 gap，且不虚增 `tx_packets/octet_count`；与 `src/switch_rtp.c:10075-10110` 实际代码一致。残余仅需 oracle 对失败注入按此冻结（R-08）。 |
| N-02 每会话固定 tick | **已关闭（设计级）** | v3 §4/§6 明确 FAST_RELAY 不注册 20ms/100ms 周期定时器，采用共享 deadline 调度或 per-session next-deadline condvar，空闲目标对齐 notimer/proxy 基线。残余为 `max_missed_packets` 在无每包 tick 下的精确等价算法和 deadline 计算定义（R-06）。 |
| N-03 RTCP ownership/tx_ctl | **基本关闭** | v3 §4 补充 `rtcp_sock_input/output`、`rtcp_from_addr`、`rtcp_frame`、`stats.rtcp`、`rtcp_interval`、`rtcp_last_sent`，RTCP fd 由 lane poll，收到包入独立高优先级有界队列，SR/RR 由会话定时器经可靠 `tx_ctl` 交给 lane 发送；RR 原始统计由 lane 维护并与 legacy `rtcp_stats` 字段对照。残余为 `RECV_RTCP_MESSAGE`/`fire_rtcp_events` 的事件语义边界（R-05），以及 RTCP 入包解析/事件是否与 legacy 完全一致的 oracle 覆盖。 |
| N-04 fallback 后重入 | **部分关闭** | v3 §3 仅明确 AUTOADJ 清除后“重新评估一次（可配置关闭自动重试）”；对 re-INVITE/hold/pause/transfer/rebridge 等触发同步降级后的**重入规则仍未定义**（是否本 call 永久 legacy，何时重新 pair_add）。残余 R-02。 |
| N-05 socket 阻塞模式恢复 | **已关闭** | v3 §5 改为 lane 使用 `MSG_DONTWAIT`，不改变 session socket 的 blocking/nonblocking 选项，legacy 恢复无需恢复选项；同时限定 `sock_input == sock_output` 同族别名 fd。需补平台 `MSG_DONTWAIT` 可用性/非 Unix 回退说明（R-10）。 |
| N-06 proxy_media-only 参考模型 | **已关闭** | v3 §1 明确首期只覆盖 `CF_PROXY_MEDIA` 同 codec relay（PCMU/PCMA），普通 non-proxy bridge 首期固定 legacy，参考模型唯一冻结为真实 proxy_media legacy 可观测行为。§2 映射表逐字段冻结 SSRC/seq/ts/marker/PT/畸形包/发送失败规则。 |
| N-07 auto/交叉引用/术语 | **基本关闭** | v3 章节引用与首期/阶段 2 术语基本一致（`route_remove` 快照明确 DTMF/CN 恒空）；`rtp-dataplane=auto` 配置语义仍未在 v3 定义（R-10），属 LOW。 |

### 2. F-01..F-19 剩余项复核（重点）

- **F-01 控制等待/唤醒（部分关闭，残余 R-01/R-09）**：v3 §6 明确 `audio_bridge_thread` 在 `FAST_RELAY` 下等待控制事件队列（hangup/transfer/re-INVITE/UNBRIDGE/bridge 消息/channel 状态变化/private event/kill signal）和下一 deadline 定时器，唤醒统一走 session channel signal/控制 eventfd/pipe，等价清单涵盖 hungup/CDR/transfer/hold/private event/channel event 等。仍未给出与现有 `switch_core_session_wake_session_thread()`、`switch_core_session_queue_message()`、`switch_channel` cond/flag 通知的具体衔接点，以及 legacy 读帧循环切换到 wait 的握手顺序（见 R-01）。
- **F-02 DTMF/CN 首期排除（已关闭，首期范围）**：v3 §1/§3 明确排除 `te/recv_te`、`cng_pt/AUTO_CNG`、带内 DTMF、DTMF 注入/回调/`bridge_filter_dtmf` 需求；阶段 2 才实现 lane 单写者。未知 PT/PT 变化触发 quiesce。首期语义边界清楚。
- **F-03 RTCP/统计/超时（部分关闭，残余 R-05/R-06）**：ownership、tx_ctl、RR 统计、seqlock 快照、挂机原因映射、`execute_on_media_timeout` 排除均补齐。仍缺：`max_missed_packets`/`-2` 超时在无每包读循环时的精确状态更新公式；RECV/SEND RTCP 事件语义；`switch_rtp_stats_t` 字段/MOS 的完整 oracle 对照清单。
- **F-04 eligibility/所有权/旧 pump 互斥（部分关闭，残余 R-01/R-04）**：v3 §3 白名单/负向测试更细，§5 状态机 `SESSION_OWNED -> QUIESCING -> LANE_OWNED`、A 主 leg 协调器、pair 事务、50ms quiesce 强制停止+快照、mailbox key 命令保留配额、poll token/generation 均闭合。仍缺：从当前 legacy 双线程 `read_frame` 阻塞循环进入 `FAST_RELAY` 控制等待的转换协议（谁先停读、如何 break/唤醒、B 如何确认停在安全点，再发 `pair_add`）；以及 eligibility 未列 jitter buffer/VAD/媒体方向等字段（R-04）。
- **F-05 bridge pair 模型（部分关闭，残余 R-01）**：v3 §5 明确 A/主 leg 协调器串行化 pair route_add/remove/rebuild，B 通过 channel message 请求 A，失败整体回滚无 half-relay；§6 定义等待清单。仍缺：A coordinator 对象归属哪个 session/线程、B 在等待 A 协调期间的状态与超时、A 自身挂机/线程退出时 pair 拆除的接管路径，以及与 legacy bridge 循环的切换握手。
- **F-06 同 codec 参考模型（已关闭，残余 R-08）**：v3 §1/§2/§3 已冻结 proxy_media-only、PCMU/PCMA 固定帧长/PT/ptime、无 CC/X/P、SSRC/seq/PT/ts/marker 规则、畸形包安全丢弃与 oracle 差异声明；普通 bridge 明确 legacy。残余：发送失败从 legacy 阻塞发送改为非阻塞丢弃是显式语义差异，需在 oracle/验收里作为已接受差异写明（R-08）。
- **F-07 媒体 bug/录音（部分关闭，残余 R-07）**：v3 §1/§3/§8 首期排除 `session->bugs`/录音/检测，运行时 `switch_core_media_bug_add/remove` 钩子同步降级；但仍未写清在 `SWITCH_ABC_TYPE_INIT` 回调与挂链之前完成 quiesce、失败时 bug 创建回滚、以及与 `bug_rwlock`/session 锁的先后顺序（“首包前”不足以覆盖 INIT 竞态）。
- **F-08 帧计数/定时驱动功能（已关闭）**：v3 §1/§3/§6 要求 answered + bridge 建立且 answer timeout/lead frames/media ack 已完成才进入；`bridge_pre_execute_app`/`exec_after_bridge`/`transfer_after_bridge`/`bridge_filter_dtmf`/`input_callback`/`bridge_generate_comfort_noise`/`bypass_media_after_bridge`/`execute_on_media_timeout` 等列入 eligibility 排除；`DEFAULT_LEAD_FRAMES` 等留在 legacy 完成。首期不再需要在 fast 内复刻帧计数逻辑。
- **F-09 写路径副作用/端点（部分关闭，残余 R-04/R-09）**：proxy-only + 无 bug/注入/播放/IVR/会议已覆盖大部分副作用，且 lane 单写者明确；仍缺 eligibility 对 SDP 媒体方向（`smode/rmode` 为 `sendonly/recvonly/inactive`）、event_hooks (`read_frame`/`write_frame`)、非 RTP/自定义 endpoint、以及 `switch_core_session_passthru()` 等写路径语义的明确检查/排除。
- **F-10 re-INVITE/hold/transfer/rebridge（部分关闭，残余 R-02）**：v3 §3 运行时触发同步 quiesce 覆盖了主要场景，A 协调器处理 transfer/rebuild；仍缺少降级后的重入策略、以及 sofia/API 等非 A 线程触发 `switch_rtp_set_remote_address`/re-INVITE 时如何串行到 A 协调器并等待 ack 的锁/线程模型。
- **F-11 eligibility 精确谓词（部分关闭，残余 R-04）**：v3 §3 增加了很多具体字段与 AUTOADJ 路径，但仍未明确列出 `rtp_session->jb/vb`、`CF_JITTERBUFFER/CF_JITTERBUFFER_PLC/CF_CNG_PLC`、`SWITCH_RTP_FLAG_VAD/DETECT_SSRC/BYTESWAP/RAW_WRITE/AUTOFLUSH/STICKY_FLUSH/NACK`、媒体流方向、`execute_on_audio_change`、event hooks / endpoint 限制、`SWITCH_RTP_FLAG_PROXY_MEDIA` 与 `CF_PROXY_MEDIA` 双重确认。
- **F-12 同 lane pair（基本关闭，残余 R-10）**：v3 §5/§8 明确首期同 lane pair；建议在 §1/§3 eligibility 也显式写“跨 lane/已活跃别处/迁移均 legacy”，并明确建桥时 lane 容量预留与回滚。
- **F-13 安全/生命周期（基本关闭）**：v3 §5 的 32-bit slot token、slot 复用条件、generation、lane pool、handle 元组、key 命令独立配额/completion、lane 不取 session 锁、不传裸指针、日志限速、无 session close 竞争均到位；残余为具体实现/测试验收（TSAN/ABA/fd 注入），架构层已闭合。
- **F-14 基准/验收（部分关闭，残余 R-03）**：Stage 0 真实数据证明旧 standalone 模型严重低估基线与平台 socket floor，并诚实指出 1000 legs 下对 notimer/proxy 的 10x 低于 6.45 µs 物理下界。但 v3 §1 仍表述“相对 FS 现有路径 ≥10x”，§7 仅给出“待 Owner 确认”的 ticking-only 建议；在 Owner 决策前验收基线未冻结。另外 Stage 0 harness 明确不含 RTCP，而首期范围包含 RTCP（lane poll + SR/RR via `tx_ctl`），phase 1 复测需加入 RTCP 工作量与 event/统计 oracle。
- **F-15 lane 公平性/过载（基本关闭）**：v3 §5 增加 key 命令保留配额，避免 flood 饿死 quiesce/teardown；v2 §6 的 batch/每 fd 上限继续作为继承契约；残余为具体每 fd 配额/轮转算法实现（LOW）。
- **F-16 内存模型（已关闭）**：v3 §5 明确无热路径 RCU、poll token/generation、MPSC 邮箱、seqlock 快照、值拷贝；残余为实现层 atomic/seqlock 细节（LOW）。
- **F-17 可移植性（部分关闭，残余 R-10）**：Unix epoll/kqueue 与平台限制明确；仍缺 `MSG_DONTWAIT` 在目标平台不可用时的处理、非 Linux/macOS Unix/Windows 编译与配置回退、与 APR `switch_socket` fd 生命周期细节。
- **F-18 事件/统计等价（部分关闭，残余 R-09）**：v3 §4/§6 覆盖 hangup/CDR/统计/answer timeout/lead frames/media ack/private event/channel event/execute_on 媒体项；仍未列出 `track_duration` 的 `SWITCH_EVENT_SESSION_HEARTBEAT`/`read_frame_count`、`CCS_ACTIVE`、bridge display/media_ack 事件、`RECV_RTCP_MESSAGE`/`SEND_RTCP_MESSAGE` 的首期处理策略。
- **F-19 配置/文档（部分关闭，残余 R-10）**：`rtp-dataplane=auto` 语义与旧 `rtp-pump-*` 运行期互斥行为仍未写清；其余术语基本收敛。

### 3. 第三轮残余项与严重级别

#### R-01 [HIGH] legacy `read_frame`/双线程 bridge 到 `FAST_RELAY` 的切换握手与 pair coordinator 生命周期未闭合

- **证据**：v3 §5 规定 pair 事务由 A/主 leg 协调器唯一发起，§1 要求 answered + bridge 建立且 lead frames/media ack 完成，§6 要求进入 fast 后 `audio_bridge_thread` 改为控制等待。但当前两腿分别阻塞在各自会话线程的 `audio_bridge_thread()` → `switch_core_session_read_frame()`（`src/switch_ivr_bridge.c:356,799`、`:979` peer 进入）；v3 没有定义：A 如何让 B 退出当前阻塞读帧、两线程何时到达安全等待点、`pair_add` ack 前后双方状态、A 自身退出/挂机时 B 如何接管 pair 拆除，以及 B 等待 A 协调的超时/failure。
- **影响**：若 `pair_add` 在 B 仍处于 legacy 读循环或仍在写 RTP 时发生，会破坏“单一写者”并产生丢包/双写/seq 错乱；若 A 先切换而 B 未切换，则出现短暂 half-relay 或死锁等待。
- **建议**：在 v3 补一个 `LEGACY_BRIDGE`/`WAIT_CONTROL` 过渡状态和明确握手：A 通过 channel message/控制唤醒 B → B 从 `read_frame` 返回并进入控制等待/确认无在途读写 → A 发起 `pair_add` → 双方 ack 后同时进入 `FAST_RELAY`；定义 B 等待超时回滚、A 挂机时的 pair 拆除接管、以及 coordinator 归属（会话 A 的桥接控制对象，不从 lane 回调）。把该握手加入 oracle/churn 用例。

#### R-02 [HIGH/MEDIUM] 运行期降级后的重入策略仍未定义

- **证据**：v3 §3 仅 AUTOADJ 的“首包确认后重新评估一次”有重入说明；re-INVITE/PT/codec/ptime/地址族/端口/hold/pause/mute/transfer/rebridge 均“立即同步 quiesce 降级 pair”，但全文未说明该 call 之后是否再次 `pair_add`、何时重检 eligibility、以及重新进入是否需要重建 pair。v3 §5 有 `pair_add/remove/rebuild` 词汇但未定义 `rebuild` 触发条件。
- **影响**：若实现成每次 re-INVITE/一次 hold 后永久 legacy，长通话与真实 SIP 场景下 fast path 覆盖率迅速归零；若实现重入，则需要与 R-01 相同的双线程握手/eligibility 复检，否则会产生 half-relay 或旧 route 复活。
- **建议**：首期明确写死一种策略（建议：**发生任何运行期降级后本 call 不再重入 FAST_RELAY**，除非 Owner 要求并另行评审重入协议），并在 §9/oracle 的 churn 测试中声明永久 legacy 的预期行为；若首期要支持重入，则需要补充 re-eligibility 时机（媒体重新 ready/answer）、pair rebuild 协调和 seq/SSRC 连续性规则。

#### R-03 [HIGH] 验收基线/Owner 决策未冻结，且 Stage 0 负载与首期 RTCP 范围不一致

- **证据**：v3 §1 目标写“同 codec relay 媒体面吞吐/每路 CPU 相对 FS 现有路径 ≥10x”；§7 据 Stage 0 数据指出 macOS 1000 legs 相对 notimer/proxy 10x 低于 6.45 µs 物理下界，建议以 normal ticking 为主验收（待 Owner 确认）；旧验收 §9.3 要求“ticking 与 no-tick 均 10x”。Stage 0 report §2 已诚实声明 harness 只测 PCMU 20ms、无 RTCP/录音/DTLS/SRTP/ICE，且未经 SIP/sofia；而 v3 首期包含独立 RTCP socket poll、RR 统计、SR/RR 经 `tx_ctl` 发送。
- **影响**：在 Owner 确认前阶段 1 的成功标准不明确；若主场景不加入 RTCP，会低估首期 fast path 的控制面成本，也无法验证 RTCP oracle；若坚持“对 FS 现有路径（proxy_media）也 10x”，macOS 1000 legs 物理不可达，项目会在阶段 1 末才发现验收不可满足。
- **建议**：把 Owner 决策作为阶段 1 的显式前置门（v3 已写“待 Owner 确认”，建议把可选项和推荐方案写死到具体数值/平台）；Stage 1 harness 必须在主场景或独立矩阵中加入周期性 RTCP + RR/SR + `tx_ctl`，并加入 sendto 失败、畸形包、负向 eligibility、并发 pair 切换 oracle；对 macOS/Linux 分别冻结平台阈值，不再宣称未实测平台数据。

#### R-04 [MEDIUM] eligibility 仍缺少若干会改变媒体语义的精确字段/检查

- **证据**：v3 §3 列表虽大幅扩充，但未列出：`rtp_session->jb/vb` 与 `CF_JITTERBUFFER`/`CF_JITTERBUFFER_PLC`/`CF_CNG_PLC`；`SWITCH_RTP_FLAG_VAD/DETECT_SSRC/BYTESWAP/RAW_WRITE/AUTOFLUSH/STICKY_FLUSH/NACK/MUTE`；SDP 媒体方向 `engine->smode/rmode`（`sendonly/recvonly/inactive`，现有 `switch_core_media_write_frame()` 会按 flow 抑制写入，`src/switch_core_media.c:3374-3382`）；`session->event_hooks.read_frame/write_frame`；`switch_core_session_passthru()`；`execute_on_audio_change`；以及限制 endpoint 类型为使用 `switch_rtp` 的 RTP endpoint（避免自定义 `io_routines` 被绕过）。
- **影响**：这些条件在真实配置中可能存在（jitter buffer 变量、VAD、方向性 SDP、第三方模块 read/write hook、自定义 endpoint），漏判会让“看起来 eligible”的通话丢失语义或绕过功能。
- **建议**：在 §3 增加逐项精确枚举与负向测试；首期默认 deny，并明确同一 `switch_rtp_t` 的 `SWITCH_RTP_FLAG_PROXY_MEDIA` 已置位、`CF_PROXY_MEDIA` 已置位、无上述 flags/hooks/jb、方向为双向/显式支持的单向。

#### R-05 [MEDIUM] RTCP 接收后的会话事件/解析语义与 `fire_rtcp_events` 边界仍需冻结

- **证据**：v3 §1/§3 排除 `fire_rtcp_events`；§4 将收到的 RTCP 送入高优先级有界队列，但未写会话消费该事件后是否触发 `SWITCH_EVENT_RECV_RTCP_MESSAGE`、是否用 `rtcp_frame` 解析 sender report/report block 更新 channel 变量/事件，以及 `SEND_RTCP_MESSAGE` 关闭后的会话行为。现有代码中 `RECV_RTCP_MESSAGE` 在 `switch_core_media_read_frame()` 内由 `switch_rtcp_zerocopy_read_frame()` 驱动（`src/switch_core_media.c:2982-3060`），而 `fire_rtcp_events` 仅控制出向 `SEND_RTCP_MESSAGE`（`src/switch_core_media.c:8619-8623`、`src/switch_rtp.c:2880-2881`）。
- **影响**：legacy 与 fast 的 RTCP 事件可见性不一致，oracle 难以逐事件对照；监控/外部模块可能依赖 `RECV_RTCP_MESSAGE`。
- **建议**：明确 fast 是否有 `RECV_RTCP_MESSAGE`（以及事件字段 `RTP-Timestamp/RTP-Rate` 来自快照何处）、是否在 eligibility 中排除依赖该事件的配置，或首期将 RTCP receive 事件统一按 legacy 语义产生；在 oracle 中逐字段测试 SR/RR 生成与 RTCP 入队/事件/统计。

#### R-06 [MEDIUM] 无每包读循环后的 `max_missed_packets` 与 `media_timeout` 精确算法未定义

- **证据**：v3 §4 规定会话通过 deadline scheduler 检查 `media_timeout`/`max_missed_packets`，并给出挂机原因映射（`-2`、`MEDIA_TIMEOUT`），但未定义 lane 快照如何在无每包 tick 时计算连续 miss/expected 包数及阈值触发时刻。legacy 中 `missed_count` 在 `rtp_common_read()` 的 poll/read timeout 路径递增并受 `max_missed_packets` 与 timer 交互影响（`src/switch_rtp.c:8689-8700,8753-8757`）。
- **影响**：同一丢包模式可能在 legacy/fast 下得到不同 `-2`/`MEDIA_TIMEOUT` 挂机时间或原因，影响 oracle 和 CDR。
- **建议**：定义基于序列号期望值/时间窗口的等价公式（或明确首期 proxy eligible 下禁用 `max_missed_packets` 只保留 `media_timeout` 并按 last_activity deadline 判定），并加入丢包/静音 time oracle。

#### R-07 [MEDIUM] media bug/录音同步降级的调用顺序与 INIT/锁竞态未明确

- **证据**：v3 §3/§8 要求 bug 增删在“首包前”同步 quiesce；但 `switch_core_media_bug_add()` 在调用线程中先执行 `SWITCH_ABC_TYPE_INIT` 回调、再挂入 `session->bugs`（`src/switch_core_media_bug.c:920-1015`），且持有 `bug_rwlock` 的段落与快路径控制等待可能并发。v3 未说明 quiesce 是在 INIT 之前、返回成功之前，还是仅在首帧之前；也未说明 `swap_rtp` 锁/`bug_rwlock` 与 lane ack 等待的锁顺序。
- **影响**：录制/检测回调可能在仍由 lane 独占媒体期间启动，产生首帧丢失或 event 顺序错误；若 quiesce 失败但 bug 已挂载，后续恢复/删除状态不一致。
- **建议**：明确在 `switch_core_media_bug_add` 进入 INIT 前完成 pair quiesce；ack 超时/失败则返回错误并不挂链（或回滚）；给出与 `bug_rwlock`/session 锁的锁顺序，禁止持锁等待 lane completion；同理覆盖 remove/pause/resume/transfer/flush。

#### R-08 [LOW/MEDIUM] 非阻塞发送失败 vs legacy 阻塞发送的语义差异需在验收中显式接受

- **证据**：v3 §2 规定 lane 用 `MSG_DONTWAIT`，`EAGAIN/ENOBUFS/EINTR` 不重试、计 `tx_drops`，seq 预递增；legacy proxy 在阻塞 socket 上发送通常会重试/阻塞直至成功。v3 只说“错误限速日志”，未在 §10/oracle 将其列为刻意存在的行为差异。
- **建议**：在 oracle/验收契约中显式记录该差异（发送失败注入用例断言 drop 计数、seq 预递增行为、统计不虚增），并确认是否接受高负载下丢包替代阻塞的语义；若要求与 legacy 完全一致，需要另设重试/背压策略（与热路径目标权衡）。

#### R-09 [LOW] bridge 等价清单仍缺 heartbeat/CCS_ACTIVE/事件细节与具体 wake hook

- **证据**：v3 §6 清单未包含 `switch_core_session_read_frame()` 中的 `track_duration` heartbeat（`SWITCH_EVENT_SESSION_HEARTBEAT`/`read_frame_count`，`src/switch_core_io.c:150-180`）、首次成功读帧设置 `CCS_ACTIVE`（`:950-960`）、`switch_ivr_bridge_display`/`media_ack` 事件在快路径入口后的可见性（是否均在进入 fast 前完成），以及 `switch_core_session_wake_session_thread()` 与 session channel cond 的具体唤醒绑定。
- **建议**：把这些纳入 §6 等价清单和 oracle（未实现或 legacy-only 的项明确排除/记录），并明确 wake 的最小 API 列表（message/private event/channel state/kill/dtmf/deadline/control eventfd）。

#### R-10 [LOW] 配置/平台/统一 scope 小缺口

- **证据**：v3 未定义 `rtp-dataplane=auto` 行为与非 Unix/旧 pump 配置在运行期的具体校验顺序；§5 使用 `MSG_DONTWAIT` 但未说明平台不可用（旧代码 `switch_rtp_pump.c` 有 `#ifndef MSG_DONTWAIT #define 0` 退化）时的 fallback；同 lane/cross-lane 限制只在 §8 提及，建议同步写入 §1/§3 eligibility；`execute_on_audio_change`/endpoint hook 等残余字段见 R-04。
- **建议**：补齐配置表、平台支持矩阵（Linux/macOS 优化，其余编译兼容并自动 legacy）、`MSG_DONTWAIT` 平台处理，以及 §1/§3 的范围句。

### 4. 阶段 0 报告复核意见（architecture 视角）

- **真实路径/基线可信度**：Stage 0 harness 比旧 standalone 模型可信（真实 `libfreeswitch`/session/bridge/`switch_rtp`/UDP 子进程 peer + path proof），且诚实披露未走 SIP/sofia、无 RTCP/录音/DTLS/SRTP/ICE、5000 legs 受 macOS `maxprocperuid` 限制等边界；`ts_jumps` 在 ticking 下出现差异也被如实记录。作为阶段 0 校准合格。
- **需在阶段 1 补齐**：① 主验收/对照矩阵加入独立 RTCP（lane poll + SR/RR via `tx_ctl` + RR 统计）以及 sendto 失败注入、畸形包/负向 eligibility、并发 pair 切换 oracle，否则阶段 1 fast path 的 RTCP 工作量未计入；② Owner 需在阶段 1 编码前确认平台分区阈值（macOS ticking-only vs no-tick/proxy 物理下界；Linux 用同 harness 重测 floor/三基线）；③ 基准/路径证明若声称“production-faithful”，阶段 1 应至少增加真实 sofia/SDP 端到端 smoke（可独立于主 per-packet 数字）；④ `oracle` 中 `ts_jumps` 需按 legacy 基线冻结（ticking 有真实差异），不能把“ts 连续”作为双方共同硬断言。

### 5. 第三轮结论

**Verdict：ACCEPT WITH CHANGES**

v3 在架构契约层面已经基本闭合第二轮的核心问题：首期 proxy_media-only + 唯一 legacy proxy oracle、RTCP ownership/tx_ctl、无每会话固定 tick 的 deadline 等待、bridge 等待与等价清单、默认 deny 的 eligibility 与负向 oracle、pair 协调/所有权/quiesce 超时/强制丢弃、poll token/generation、安全与内存模型都明确到可实施程度；N-01..N-03、N-05、N-06 已关闭或基本关闭。

进入阶段 1 编码前仍需完成：

1. **R-01（HIGH）**：冻结 `LEGACY_BRIDGE -> WAIT_CONTROL -> FAST_RELAY` 双线程握手与 A coordinator 生命周期/故障接管；
2. **R-02（HIGH/MEDIUM）**：明确运行期降级后的重入策略（建议首期声明降级后本 call 不再重入并纳入 churn 预期）；
3. **R-03（HIGH）**：Owner 确认平台化验收阈值；阶段 1 harness 纳入首期 RTCP 工作量与相关 oracle；
4. **R-04/R-05/R-06（MEDIUM）**：补齐 eligibility 剩余字段（jitter buffer/VAD/媒体方向/hooks/endpoint）、RTCP 接收事件语义、`max_missed_packets`/`media_timeout` 无 tick 等价算法；
5. **R-07（MEDIUM）**：明确 media bug/录音 quiesce 必须先于 INIT/挂链及锁顺序；
6. **R-08..R-10（LOW）**：记录非阻塞发送差异 oracle、补 heartbeat/CCS_ACTIVE/wake hook 清单、配置/平台/`auto`/同 lane scope 说明。

---

## 第四轮聚焦复审（v4）

复核对象：`docs/review/media-dataplane/redesign-v4.md`（基线 `831329c032`，对照当前工作区源码 `src/switch_ivr_bridge.c`、`src/switch_core_session.c`、`src/switch_core_media.c`、`src/switch_rtp.c`、`src/switch_core_media_bug.c`、`src/switch_channel.c` 等）。只读架构复审。Owner 口径已冻结：10x 验收不放宽、不降档，生产档 2000/5000 calls 的 10x 是阶段 1 目标，Stage 0 的 naive epoll floor 不是物理墙。

### 1. R-01..R-10 关闭状态

| 项 | 状态 | 复核结论 |
| --- | --- | --- |
| R-01 legacy 双线程到 FAST_RELAY 切换握手与 coordinator 生命周期 | **部分关闭** | v4 §6.1 已补齐 `WAIT_CONTROL_PAUSED -> WAIT_CONTROL_READY -> PAIR_ADD_PENDING -> FAST_RELAY`、B 暂停 ack、pair_add 整体拒绝/回滚、A 退出时幂等 quiesce 与 B acting coordinator。但现有控制消息/状态变化路径会通过 `kill_channel(BREAK)` -> `switch_rtp_break()` 写 lane 已接管的 socket 并 ping 包，且 §6.6 禁止 `break` 与 §7 要求 `switch_rtp_break` 立即唤醒互相冲突；A 角色选择与 lease 刷新细节也未写明（A4-01、A4-10）。 |
| R-02 降级后重入策略 | **基本关闭** | §1.2 明确首期任何运行期降级后 `LEGACY_PERMANENT`、无 `pair rebuild`、AUTOADJ 首次进入前唯一例外，并写入 `downgrade_reason`/churn 断言。残余 AUTOADJ“源确认”与窗口超时清除的区分未定义（A4-09，LOW）。 |
| R-03 验收基线与 Owner 决策 | **已关闭** | Owner 2026-12-15 决策落地：生产档 2000/5000 calls 10x 固定目标、禁止用 normal ticking 降格基线、naive epoll floor 明确不是物理墙，阶段 1 要求 production-like 多 lane/批量/busy-poll/io_uring/AF_XDP 实测优化，并补 RTCP-on 矩阵与差分/negative oracle。仅文档小问题：§8.1 混入一处非中文词 `گزارش`（`redesign-v4.md:483`），以及畸形包差分 oracle 与 §3 的冲突见 A4-08。 |
| R-04 eligibility 精确字段 | **部分关闭** | §2 扩充了 proxy/codec/方向/标志/业务路径/bug/RTCP/拓扑等默认 deny 谓词，但仍引用了错误的字段/API/哨兵值（`te/recv_te == 0`、`switch_core_session_passthru()` 为 false），且未精确排除通道级 video/text 多流路径（A4-04，MEDIUM）。 |
| R-05 RTCP 事件语义与边界 | **部分关闭** | §4 冻结了 RTP/RTCP 参考模型分离、SR/RR 字段、RR 统计、事件字段、队列容量与队列溢出必达降级、`stats.rtcp` 纳入 ownership。仍缺 lane 入队 RTCP recv 事件后的 session 唤醒源，以及 `stats.rtcp` 单写者与 session 生成 SR/RR 的事务归属/period 重置竞态（A4-05、A4-06，MEDIUM）。 |
| R-06 `max_missed_packets`/`media_timeout` 无 tick 算法 | **未关闭** | §5.1 给出了 last_activity 更新事件、时钟和 `execute_on_media_timeout`/`MEDIA_TIMEOUT` 映射，但 §2/§5.1 的 `max_missed_packets == 0` 与现有 `media_timeout` 会派生非零 `max_missed_packets` 直接矛盾，使 fast media_timeout 路径在真实配置下不可进入（A4-02，HIGH）；快照发布周期与 §5.1 ≤10ms 超时检查延迟也存在数值冲突（A4-07，MEDIUM）。 |
| R-07 media bug/录音 quiesce 顺序 | **部分关闭** | §6.3 明确 quiesce 在不持 `bug_rwlock`/会话锁时发起、失败不执行 INIT/不挂链、禁止持锁等 lane completion。但 §6.3 写的是“恢复 legacy bridge 后才执行 INIT 回调、挂链”，与现有 INIT 先于挂链的代码顺序叠加会形成恢复读写后的竞态和首帧丢失（A4-03，MEDIUM）。 |
| R-08 非阻塞发送 vs legacy 阻塞语义差异 | **部分关闭** | §3 已把 `EAGAIN/ENOBUFS/EINTR` 非阻塞丢弃、seq 消耗、`tx_drops` 计法和失败注入 oracle 写为显式差异。但未记录 legacy proxy 硬发送错误会以 `-1` 结束 bridge，而 fast 继续通话的额外差异；畸形包丢弃表与 §8.3 差分 oracle 也不一致（A4-08，MEDIUM）。 |
| R-09 事件等价与具体 wake hook | **部分关闭** | §7/§2 已将 heartbeat/`track_duration`/`read_frame_count` 依赖者排除，并把 answered、lead frames、media ack/display、`CCS_ACTIVE` 放入进入 gate，列出等待源类型。但尚未落到与现有 `switch_core_session_queue_message`/`switch_core_session_wake_session_thread`/`kill_channel`/`switch_rtp_break` 的明确衔接点，且 RTCP recv 事件缺少唤醒（A4-01、A4-05）。 |
| R-10 配置/平台/同 lane scope | **已关闭** | §1.3/§1.1/§2 已定义 `auto`（阶段 1 等价 `proxy`）、配置表与默认值、`rtp-pump-threads>0` 拒绝启用、`MSG_DONTWAIT`/非 64 位回退、Linux/macOS 支持矩阵和同 lane/跨 lane legacy。配置默认 `heartbeat-ms=50` 与 §5.1 `≤10ms` 的冲突归入 A4-07；§8.1 `redesign-v4.md:483` 的 `گزارش` 拼写为非阻塞文档问题。 |

### 2. 残余 Findings

#### A4-01 [HIGH] FAST_RELAY 现有控制唤醒路径会经 `switch_rtp_break()` 写 lane 已接管的 socket，且 §6.6 与 §7 自相冲突

- **证据**：
  - v4 §6.6（`redesign-v4.md:407-415`）把 `break` 列入 FAST_RELAY 禁止/改道 API，要求走 coordinator 控制事务；v4 §7（`redesign-v4.md:425-426`）又要求 `switch_rtp_break` 和 channel kill/hangup 必须立即唤醒。
  - 现有消息/状态路径：`switch_core_session_queue_message()` 入队后调用 `switch_core_session_kill_channel(session, SWITCH_SIG_BREAK)`（`src/switch_core_session.c:1050-1063`）；`switch_core_session_signal_state_change()` 同样 `kill_channel(BREAK)`（`src/switch_core_session.c:1487-1500`）；sofia 的 `sofia_kill_channel()` 在 BREAK 分支调用 `switch_core_media_break()`（`src/mod/endpoints/mod_sofia/mod_sofia.c:1285-1291`）；`switch_core_media_break()` 调 `switch_rtp_break()`（`src/switch_core_media.c:13273-13286`）。
  - `switch_rtp_break()` 在 `flag_mutex` 下写 `SWITCH_RTP_FLAG_BREAK`，并在非 NOBLOCK 时调用 `ping_socket()`（`src/switch_rtp.c:5803-5845`）；`ping_socket()` 通过 `switch_socket_sendto()` 向 `sock_input` 和 `rtcp_sock_input` 写入 4 字节 `UINT_MAX`（`src/switch_rtp.c:3669-3678`）。
- **影响**：FAST_RELAY 下每次给会话排消息、发信号或状态变化（包括 PAUSE_MEDIA/coordinator 消息本身）都会从 session 线程直接写 lane 正在 poll 的 UDP socket、并发修改 `switch_rtp_t` 标志，并把手机会产生 `source_drops` 的 4 字节包注入 lane 接收路径；同时该动作并不经过 §6.6 的 pending_bits/eventfd 唤醒协议，违反单写者/所有权契约。这是 R-01/R-09 的真正阻塞点，不是实现细节。
- **修复建议**：在 v4 §6.1/§6.6/§7 明确 FAST_RELAY 唤醒钩子的改造边界：
  1. 增加 leg/session 的 `FAST_RELAY_CONTROL_OWNED` 判定，`switch_core_media_break()`/`switch_rtp_break()` 在该状态下**只**置 session `pending_bits`（BREAK/KILL 位）并写控制 eventfd/pipe（或经 coordinator `coord_request`），绝不获取 rtp 锁、绝不 `ping_socket()`/写 fd；legacy 路径行为保持不变。
  2. 明确 `switch_core_session_queue_message()`、`switch_core_session_signal_state_change()`、`switch_channel_hangup()/set_state()`、`switch_core_session_wake_session_thread()` 如何同时唤醒新的控制等待（eventfd/cond）与既有 `session->cond`，避免只唤醒一个等待方。
  3. 删除 §7 “`switch_rtp_break` 立即唤醒”的歧义表述，改为明确在 FAST_RELAY 下 `switch_rtp_break` 被重定向为无 socket 副作用的 control wake，并加入负向测试：fast 期间高频 queue_message/kill_channel(BREAK) 断言 lane `source_drops` 不增加、无并发 socket write、唤醒延迟 ≤ 控制阈值。

#### A4-02 [HIGH] `max_missed_packets == 0` eligibility 与 `media_timeout` 派生值矛盾，导致 fast media_timeout 路径不可达

- **证据**：
  - v4 §2 第 8 条要求 `max_missed_packets == 0`（`redesign-v4.md:109`），§5.1 再次要求首期 eligibility `max_missed_packets == 0`（`redesign-v4.md:209-210`），同时 §5.1 又专门定义 fast `media_timeout` 算法（`redesign-v4.md:211-226`）。
  - 真实代码中 `check_media_timeout_params()` 只要 `engine->media_timeout` 非 0，就计算并设置非零 `max_missed_packets`：`engine->max_missed_packets = (samples_per_second * media_timeout / 1000) / samples_per_packet` 并调用 `switch_rtp_set_max_missed_packets()`（`src/switch_core_media.c:2787-2793`）；`media_timeout` 来自通道变量 `media_timeout`/`media_timeout_audio`（`src/switch_core_media.c:2755-2785`）。
  - legacy 读循环在有 `media_timeout && last_media` 时走 `check_timeout()`，否则才用 `max_missed_packets` 返回 `-2`（`src/switch_rtp.c:8689-8701`、`src/switch_rtp.c:8752-8758`）。
- **影响**：生产上任何配置了 `media_timeout` 的通道，其 `rtp_session->max_missed_packets` 都会被自动置为非 0（例如 60s 对应 3000 包），按 v4 §2/§5.1 会被 eligibility 拒绝为 legacy；这正好让 §5.1 花费篇幅冻结的 fast `media_timeout` 逻辑在真实配置中永远进不去，且与“支持 media_timeout、只排除 max_missed `-2` 行为”的目标自相矛盾。
- **修复建议**：区分 `max_missed_packets` 的来源。在 core_media/engine 增加显式记录（例如 `max_missed_source` 或保存用户配置的 `rtp_timeout_sec`），eligibility 改为：拒绝显式由 `rtp_timeout_sec`/用户 max_missed 配置驱动的 `max_missed_packets > 0`；允许由 `media_timeout` 自动派生且 `media_timeout > 0` 的通道进入 fast（fast 只用 `last_activity_ns + media_timeout` 判定，不仿造 missed_count）。在 §2/§5.1 写明精确谓词，并加入 `media_timeout` 变量的 positive/negative 测试。

#### A4-03 [MEDIUM] media bug quiesce 后先恢复 legacy bridge、再执行 INIT/挂链，产生并发与首帧缺口

- **证据**：
  - v4 §6.3 写“quiesce 成功且双方恢复 legacy bridge 后才执行 `SWITCH_ABC_TYPE_INIT` 回调、挂链”（`redesign-v4.md:325-330`），§6.2 描述 `LEGACY_RESUME` 后双方立即进入 legacy bridge（`redesign-v4.md:318-321`）。
  - 真实 `switch_core_media_bug_add()` 的 INIT 回调在挂链之前执行（`src/switch_core_media_bug.c:956-965`），之后才在 `bug_rwlock` 下把 bug 挂到 `session->bugs`（`src/switch_core_media_bug.c:977-1001`）；legacy bridge 循环一旦恢复就立即 `read_frame`/`write_frame`（`src/switch_ivr_bridge.c:799`、`:818`），并在读/写帧路径检查 `session->bugs`/`bug_rwlock`（`src/switch_core_io.c:433-520` 相关 bug 分支）。
- **影响**：恢复 legacy 读写后再执行 INIT/挂链，会与另一个线程上的 bug_add INIT 并发；在挂链完成前进入的帧不会被该 bug 处理（“首帧监听”失败），且 INIT 失败/回滚路径需要从已恢复的 bridge 再退回，状态一致性复杂。
- **修复建议**：将 §6.3 顺序改为：lane quiesce ack 后让双方 session 线程停在 `WAIT_CONTROL`/暂停态（不发送 `LEGACY_RESUME`、不恢复 read/write），此时执行 `SWITCH_ABC_TYPE_INIT` 与挂链/必要 flag 设置（仍不持 `bug_rwlock`/channel lock 等 lane）；全部成功后再发起 `LEGACY_RESUME` 恢复 legacy bridge；INIT 失败则回滚已分配资源并直接 `LEGACY_RESUME`（不挂链）。remove/pause/flush 同样把“暂停态内执行”与“恢复”拆成明确两步，补 INIT 并发与失败回滚测试。

#### A4-04 [MEDIUM] eligibility 谓词引用了错误的字段/API/哨兵值，且缺少显式多流排除

- **证据**：
  - v4 §2 第 1/5 条写 `switch_core_session_passthru()` 为 false、`te/recv_te == 0`、`cng_pt == 0`（`redesign-v4.md:76`、`redesign-v4.md:96`）。
  - 真实 `rtp_session->te/recv_te/cng_pt` 初始化哨兵是 `INVALID_PT = 255`（`src/switch_rtp.c:74`、`:5172-5174`），而 mparams 的 `te/recv_te/cng_pt` 才是 0 表示未协商（`src/switch_core_media.c:5890-5923`、`:6459`）；payload type 0 本身是合法 PCMU，不能用 0 当 rtp 字段哨兵。
  - `switch_core_session_passthru()` 不是 getter，而是 setter（`src/switch_core_media.c:15032-15051`），并且仅当通道变量 `disable_audio_jb_during_passthru` 为真时才切换 `SWITCH_RTP_FLAG_PASSTHRU`；legacy 同 codec bridge 每轮都会调用 `switch_core_session_passthru(session_a, AUDIO, TRUE)`（`src/switch_ivr_bridge.c:513-521`）。按字面“`switch_core_session_passthru()` 为 false”检查会与实际代码/API 不符。
  - 音频 bridge 还会根据通道 flag `CF_HAS_TEXT`/`CF_VIDEO` 启动 text/video bridge 线程（`src/switch_ivr_bridge.c:583-606`、`:780-788`），而 v4 §2 只在 RTP flags 中列 `VIDEO`/`TEXT`（音频 engine 的 rtp_session 不会带这些标志），未精确排除通道级多流或对应 video/text engine。
- **影响**：实现者按字面写 eligibility 很可能把所有正常无 TE/CN 通话判为不 eligible，或错误放过多流通话导致 audio lane 与 legacy video/text 线程语义混杂。
- **修复建议**：在 §2 写死精确字段与哨兵：
  - `smh->mparams->te == 0 && smh->mparams->recv_te == 0 && smh->mparams->cng_pt == 0`，等价断言 `rtp_session->te == INVALID_PT && rtp_session->recv_te == INVALID_PT && rtp_session->cng_pt == INVALID_PT`（注意 `INVALID_PT` 在 switch_rtp.c 为文件内常量，需要暴露/统一谓词 API）；
  - 直接检查 `!switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_PASSTHRU)` 而非调用 setter；
  - 显式加入 `CF_AUDIO` 为真、`CF_VIDEO`/`CF_HAS_TEXT`/`CF_IMAGE_SDP` 为假、`v_engine->rtp_session == NULL && t_engine->rtp_session == NULL`、`event_hooks.video_read_frame/video_write_frame/text_read_frame/text_write_frame == NULL` 的检查（或明确首期允许 audio-only 会话，拒绝多流）；并补齐对应负向测试。

#### A4-05 [MEDIUM] RTCP 接收事件入队后没有 lane→session 唤醒源，事件延迟/溢出风险

- **证据**：
  - v4 §4.1（`redesign-v4.md:177-181`）规定 lane poll RTCP fd 读出合法包后入每 leg 有界队列，session 消费时 fire `SWITCH_EVENT_RECV_RTCP_MESSAGE`；§4.2（`redesign-v4.md:193-204`）规定队列容量 4/共享池 256，溢出触发必达降级。
  - v4 §7 的 FAST_RELAY 等待源只有会话控制事件、deadline、可靠 fault bit（`redesign-v4.md:419-426`），没有“RTCP 事件到达”；§6.6 唤醒协议中 producers 只有命令入队/fault bit（`redesign-v4.md:386-399`）。
  - legacy 路径在每次 `switch_core_media_read_frame()` 中同步检查 `switch_rtcp_zerocopy_read_frame()` 并立即 fire 事件（`src/switch_core_media.c:2982-3055`）。
- **影响**：fast 下 RTCP 到达只进队列，session 若在 control wait 的 eventfd/cond 上睡眠，要到下一个 deadline（可能是 RTCP 生成/media_timeout/5s 级别）才被唤醒消费；连续 RTCP 到达可延迟事件、抬高队列占用甚至溢出触发不必要的 `LEGACY_PERMANENT` 降级，且事件时间序与 legacy oracle 不一致。
- **修复建议**：在 §4.1/§6.6/§7 增加 lane→session 的 RTCP 事件唤醒位：lane 入队成功后对目标 session `_Atomic pending_bits` 置 `RTCP_EVENT_PENDING`（release）并写 eventfd/pipe（与 §6.6 check-then-wait 同一协议），session 唤醒后 drain RTCP 队列并按 FIFO fire 事件；明确需要每事件唤醒还是按 leg 合并唤醒（并给出延迟上限测试）、队列满时的唤醒/必达降级顺序。加入 RTCP-on oracle 断言事件延迟、FIFO、无静默丢失。

#### A4-06 [MEDIUM] `stats.rtcp` 单写者声明与 session 定时生成 SR/RR 之间缺少事务/epoch 归属定义

- **证据**：
  - v4 §4.1 写 `stats.rtcp` 由 lane 独占写、session 只读版本化快照，同时“按 `rtcp_interval` 重置 period 字段”（`redesign-v4.md:166-175`）；但又规定 session 按 deadline 生成 SR/RR 包并通过 `tx_ctl` 交给 lane，lane 只校验包长/RTCP header/type/generation/目标 fd 后发送（`redesign-v4.md:186-189`、§7 `redesign-v4.md:437-438`）。
  - legacy 生成路径会同步修改 `stats.rtcp`：`rtcp_generate_report_block()` 累加 `cum_lost`、更新 `fraction/lost/highest/jitter/lsr/dlsr` 并递增 `rtcp_rtp_count`（`src/switch_rtp.c:1988-2041`）；SR 分支重置 `sent_pkt_count = 0`（`src/switch_rtp.c:2879`）；报告后重置 `last_rpt_cycle/last_rpt_ext_seq/last_rpt_ts/period_pkt_count`（`src/switch_rtp.c:3058-3066`）。
- **影响**：若 session 从快照计算 report block 再 `tx_ctl` 发送，而 lane 在发送成功时另算/重置 period，快照与发送之间到达的 RTP 包会造成丢包计账错位（period 被清零但 lost 基于旧快照）或 double-writer 竞态；若 `rtcp_rtp_count/cum_lost/last_rpt_*` 由 session 写，又违反单写者所有权。
- **修复建议**：二选一并写入 §4/§7：
  1. 推荐：session 只发 `rtcp_generate_tx(leg, generation, deadline_epoch)` 关键命令；lane 在自己的线程内取当刻入向统计冻结 report 字段、构造 SR/RR/SDES 并发送，发送成功才原子更新 `rtcp_rtp_count/cum_lost/last_rpt_*/period_pkt_count/sent_pkt_count/sent stats` 并发布 seqlock 快照，返回完成结果/统计副本给 session；session 完全不写 `stats.rtcp`。
  2. 或保留 session 构造，但 `tx_ctl` 必须携带 report 使用的 snapshot epoch/report block 值，lane 在该 epoch 与当前状态一致时原子提交，不一致则按新状态重算后再发；明确 `stats.rtcp` 写者仍只有 lane。
  - 在 oracle 中覆盖快照后立即到达 RTP 的区间统计一致性。

#### A4-07 [MEDIUM] 快照刷新周期/配置默认与 `media_timeout` ≤10ms 判定延迟冲突

- **证据**：
  - v4 §1.3 配置 `rtp-dataplane-heartbeat-ms` 默认 50ms（范围 10..500，`redesign-v4.md:56`）；§5.3 快照发布不每包发布，只在控制命令边界、RTCP/stats 请求、quiesce、每 10ms deadline/心跳时复制（`redesign-v4.md:263-265`）。
  - §5.1 要求 `media_timeout` deadline 到期时读 lane 快照确认 `now - last_activity_ns >= media_timeout*1e6`，以 snapshot 最新值为准（`redesign-v4.md:221-224`），并硬性要求超时检查延迟 ≤10ms、lane 心跳/快照更新周期 ≤10ms（`redesign-v4.md:227-228`）。
  - 真实 `check_timeout()` 以 `switch_micro_time_now()/1000` 与 `last_media` 比较（`src/switch_rtp.c:8365-8384`）；lane 按 §5.1 用单调纳秒 `last_activity_ns`，两者需明确时钟域映射。
- **影响**：默认心跳 50ms 时，若 deadline 检查只读最近已发布快照，`last_activity_ns` 可能滞后最多 50ms，导致接近阈值时误判超时或延迟触发，无法满足 ≤10ms 延迟断言；而若每 10ms 为所有 leg 强制发布全量 stats 快照，又与空载 CPU 目标及“无 media_timeout 不注册周期 tick”需要权衡。
- **修复建议**：在 §5.1/§5.3 冻结超时路径的新鲜度机制：要么 session 在 deadline/重调度前发送带 completion 的 `stats/activity` 关键请求（lane 在命令边界返回当刻 `last_activity_ns` 后再决定是否 hangup/重排 deadline），要么 lane 维护每 leg 原子 `last_activity_ns` 并保证对活跃 leg 的快照/心跳周期 ≤10ms、把 `rtp-dataplane-heartbeat-ms` 默认值调整为 ≤10ms 并说明空载发布只复制脏 leg/轻量字段；明确 `switch_micro_time_now()`/microsecond `last_media` 到单调 ns 的初始化与语义换算，并加入假时钟 + 真实计时 ±10ms 测试。

#### A4-08 [MEDIUM] 畸形包策略与 legacy proxy 差分 oracle 不一致，且 R-08 漏记 legacy 硬发送错误终止 bridge 的语义差异

- **证据**：
  - v4 §3 表对短包/version!=2/CC-X-P/PT 意外/payload 帧长不符均丢弃（仅 CC/X/P 注明与 legacy proxy 畸形透传“有意差异”，payload 帧长不符还会立即 `pair 降级 PAYLOAD_LEN`，`redesign-v4.md:121-131`），§8.3 又要求“同一输入流并行跑 real legacy proxy 与 new dataplane，逐包比较归一化映射”，并把畸形/CC/X-P/未知 PT/帧长变化列入 negative 矩阵（`redesign-v4.md:539-544`）。
  - legacy proxy 在读路径只做长度 `<5` 跳过与源地址检查（`src/switch_rtp.c:8876`、`:8990`），随后 `bytes && PROXY_MEDIA` 直接设置 `SFF_PROXY_PACKET` 并 `goto end`（`src/switch_rtp.c:9024-9041`），因此 5..11 字节短包、version!=2、任意 PT、CC/X/P、帧长不符都会被 legacy 转发；fast 却丢弃/降级。
  - legacy proxy 写路径在 `sendto` 返回错误时返回 `-1 * status`（`src/switch_rtp.c:10109-10117`），经 `switch_core_media_write_frame()` 返回失败（`src/switch_core_media.c:3412-3414`），bridge 循环随即 `goto end_of_bridge_loop` 结束桥接（`src/switch_ivr_bridge.c:818-822`）；v4 §3 R-08 只写“legacy proxy 阻塞 sendto 会阻塞/重试；首期接受非阻塞丢弃”，未记录 hard error 下 legacy 拆桥、fast 继续呼叫的差异。
- **影响**：按字面执行的差分 oracle 会在 all malformed 输入上失败或需要大量未声明的 allowed 规则；失败注入场景下两层行为不同（拆桥 vs 继续），不写入 oracle/验收接受差异会造成阶段 1 门禁误判。
- **修复建议**：
  1. 把 §3 畸形分类统一标注与 legacy proxy 的关系：明确 legacy proxy 对 5..11B/version!=2/未知 PT/帧长不符/CC-X-P 均透传，而 fast 首期采用安全丢弃/降级为有意差异；差分 oracle 对这些 negative 输入改为分别断言 legacy 原始行为（记录参考）与 fast 规定行为（允许字段），不要声称逐包相等；或提供带校验的 legacy peer 侧模式用于主差分矩阵。
  2. 在 §3 R-08/§8.3 显式加入 `sendto` 硬错误（非 EAGAIN/ENOBUFS/EINTR 或注入失败）语义：说明 fast 是丢弃并继续还是与 legacy 一致拆桥，给出 oracle 断言；若是接受差异，明确纳入 allowed difference 并在验收模板签字。

#### A4-09 [LOW] AUTOADJ 首次例外中“源地址确认”与 legacy 窗口超时清除未区分

- **证据**：
  - v4 §1.2 规定 AUTOADJ 初始等待仅在“收到首个源地址确认且标志清除后”重新评估一次，超时未确认维持 legacy（`redesign-v4.md:39-42`）；§2 第 7 条也未定义确认判定（`redesign-v4.md:106-108`）。
  - legacy `rtp_common_read()` 除源地址确认清除 AUTOADJ 外，还会因 `autoadj_window` 倒计时归零或 `autoadj_wait_for_advertised_interval` 超时而清除该标志（`src/switch_rtp.c:8884-8968`），并用 `auto_adj_used` 记录发生过自动调整（`src/switch_rtp.c:8934`、`:8956`、`:9208-9211`）；`RTP_BUG_ALWAYS_AUTO_ADJUST` 下还会保持/重设 AUTOADJ（`src/switch_rtp.c:8935-8948`）。
- **影响**：若实现只轮询 `!AUTOADJ` 就尝试握手，会在窗口超时未确认路径上误进入 fast，与 v4“未确认维持 legacy”相违，且远端地址可能仍是未确认的初始 SDP 地址。
- **修复建议**：在 §1.2/§2.7 写明确认判定，例如仅当 `switch_rtp_check_auto_adj()`/`auto_adj_used` 或者“收到与 SDP remote_addr 不同的锁定源并完成 set_remote_address”发生且 `AUTOADJ` 清除才触发一次重评估；窗口自然过期/`RTP_BUG_ALWAYS_AUTO_ADJUST` 未清都标记本 call `LEGACY_PERMANENT`，并加入超时未确认负向测试。

#### A4-10 [LOW] A coordinator 角色选择与 lease 刷新/超时细节未落到对称 bridge 线程模型

- **证据**：
  - v4 §6.1 定义 pair 状态由 A coordinator 持有（`redesign-v4.md:271-272`），B 在 A 线程消失且 coordinator lease 超时后成为 acting coordinator（`redesign-v4.md:298-305`），但未说明 A 的选择规则和 lease 刷新机制。
  - 现有桥接是两个对称会话线程分别进入 `audio_bridge_thread()`：caller 线程直接调用（`src/switch_ivr_bridge.c:1794`），peer 在 `audio_bridge_on_exchange_media()` 中调用（`src/switch_ivr_bridge.c:979`）；其中仅 caller 侧 `CF_BRIDGE_ORIGINATOR` 置位、peer 侧清除（`src/switch_ivr_bridge.c:1557-1558`、`:1642-1643`），`audio_bridge_thread` 内 `originator` 只控制 display/banner 等行为（`src/switch_ivr_bridge.c:415-416`）。
- **影响**：若不明确 `CF_BRIDGE_ORIGINATOR`（或 caller/main leg）为唯一 A，两个线程可能各自尝试协调，或在 inner bridge/rebridge 时两侧都无 originator 导致无人发起握手；lease 若没有刷新点和时间基准（例如 A 在 control wait 时是否心跳），B 可能在正常空闲期误判 A 消失。
- **修复建议**：在 §6.1 明确：A = 持有 `CF_BRIDGE_ORIGINATOR` 的 leg（缺失时按 bridge 创建顺序/pair token 约定唯一化），B 只通过 `coord_request` 请求；定义 coordinator lease 的刷新来源（A session 在 control wait 每条消息/超时边界更新原子 epoch 或 lane 代为刷新）、过期判定、以及 A 正常挂机/异常退出两种路径下 B 接管的具体超时与幂等操作顺序；加入 rebridge/inner-bridge/双挂机并发测试。

### 3. 第四轮结论

**Verdict：ACCEPT WITH CHANGES**

v4 已实质关闭第三轮的大部分架构缺口：R-02 的永久降级策略、R-03 的 Owner 10x 固定目标与生产档/floor/harness/oracle 门禁、R-10 的配置/平台/同 lane 边界都已冻结；R-01 的握手状态机与 coordinator 生命周期、R-05 的 RTCP 契约、R-06 的超时映射、R-07 的 bug quiesce 声明也明显前进。但 v4 仍存在两处 HIGH 级自相矛盾/不可实施点，以及若干涉及真实代码路径的中等阻塞点，不能在阶段 1 编码前直接按现稿执行：

1. **A4-01（HIGH）**：控制消息/状态变化的现有 `kill_channel(BREAK)` → `switch_rtp_break()` → `ping_socket()` 路径会写 lane 已接管的 socket，且 §6.6 与 §7 冲突；必须冻结 FAST_RELAY 下无 socket 副作用的 control wake 重定向与 session 唤醒钩子。
2. **A4-02（HIGH）**：`media_timeout` 会自动派生非零 `max_missed_packets`，与 eligibility 的 `max_missed_packets == 0` 直接冲突，使 §5.1 的 fast `media_timeout` 路径不可达；必须区分 max_missed 来源并更新谓词与测试。
3. 进入阶段 1 编码前还应关闭/冻结的中等项：**A4-03**（bug INIT/挂链与恢复 legacy 的顺序）、**A4-04**（eligibility 精确字段/哨兵/多流排除）、**A4-05**（RTCP recv 事件唤醒）、**A4-06**（`stats.rtcp` 生成事务归属）、**A4-07**（快照新鲜度/heartbeat 默认与 ≤10ms 延迟）、**A4-08**（畸形/硬发送错误 oracle 与 legacy 差异）。**A4-09/A4-10（LOW）** 可随文档修订一并补齐。

所有修复均不涉及降低 10x 验收目标或改用 normal ticking 基线；上述结论按 Owner 的 2000/5000 calls 生产档 10x 口径给出。

---

## 第四轮复核（v4.1）

复核对象：`docs/review/media-dataplane/redesign-v4.1.md`（4 号专家第四轮收敛补丁，`v4.1 > v4 > v3 > v2`；只读核对当前源码 `src/switch_rtp.c`、`src/switch_core_media.c`、`src/switch_core_session.c`、`src/switch_channel.c`、`src/mod/endpoints/mod_sofia/mod_sofia.c` 等）。Owner 口径保持：**10x 验收不放宽、不降档，Linux 2000/5000 calls 生产档 10x 为固定目标**。

### 1. A4-01..A4-10 收敛状态

| 项 | 状态 | 复核结论 |
| --- | --- | --- |
| A4-01 [HIGH] FAST 控制唤醒/`switch_rtp_break` 所有权 | **部分关闭** | v4.1 §1（`:9-21`）已冻结 `media_plane_state`、`switch_rtp_break`/`switch_core_media_break` 在非 `SESSION_OWNED` 时无 socket 副作用只走 control wake，以及 `wake_waiters` 双唤醒。但同一 hangup 路径还会经 `switch_core_session_kill_channel(SIG_KILL)` 调用 `switch_core_media_kill_socket()` → `switch_rtp_kill_socket()`，仍会 `flag_mutex` + `ping_socket()` + `switch_socket_shutdown()` lane 已接管的 fd；v4.1 未将其重定向，见 A4.1-01 [HIGH]。 |
| A4-02 [HIGH] `media_timeout` 与 `max_missed_packets == 0` 矛盾 | **已关闭（契约级）** | v4.1 §2（`:37-45`）增加 `max_missed_explicit` 来源区分；允许 `media_timeout > 0 && !max_missed_explicit` 的自动派生值，fast 只使用 `last_activity_ns + media_timeout`，显式 `rtp_timeout_sec`/max_missed 或 `media_timeout==0 && max_missed>0` 拒绝；与 `src/switch_core_media.c:2787-2793` 派生逻辑一致。需在实现时把所有 `switch_rtp_set_max_missed_packets()` 调用点（`src/switch_core_media.c:2793,2948,5343,6551,6626,9015,12780,12793`）的来源清晰标记。 |
| A4-03 [MEDIUM] media bug INIT/挂链顺序 | **已关闭** | v4.1 §6（`:251-256`）改为 quiesce ack 后双方停在 `WAIT_CONTROL` 暂停态，先执行 INIT+挂链/flags（不持 `bug_rwlock`/channel lock 等 lane），成功后再 `LEGACY_RESUME`；失败回滚不挂链再恢复，与 `src/switch_core_media_bug.c:956-1001` 的 INIT→挂链顺序兼容。 |
| A4-04 [MEDIUM] eligibility 字段/哨兵/多流 | **已关闭** | v4.1 §2（`:53-66`）冻结 mparams 与 rtp 两套哨兵、`switch_rtp_has_te_cng()` helper、`!SWITCH_RTP_FLAG_PASSTHRU`（不再误调 setter）、`CF_AUDIO` 与拒绝 `CF_VIDEO/CF_HAS_TEXT/CF_IMAGE_SDP` + video/text engine 非空 + video/text hooks + 双腿独立判定；与 `src/switch_rtp.c:74,5172-5174`、`src/switch_core_media.c:15032-15051`、`src/switch_ivr_bridge.c:513-521,583-606` 对齐。 |
| A4-05 [MEDIUM] RTCP recv 事件唤醒 | **已关闭** | v4.1 §4（`:226-229`）为 lane 入队 RTCP 事件置 per-session `RTCP_EVENT_PENDING` + 写 wake_fd，session 合并唤醒并 drain ring FIFO fire，事件唤醒/交付延迟 ≤10ms；§5（`:242-245`）纳入可靠 bit 镜像防丢失。实现时需明确该 event bit 的清位/边沿语义（见 A4.1-03）。 |
| A4-06 [MEDIUM] `stats.rtcp` 事务归属 | **已关闭** | v4.1 §4（`:199-210`）采纳 lane 内事务：session 仅发 `rtcp_generate_tx(leg, generation, deadline_epoch)`，lane 冻结入向统计构造并发送，仅成功后原子更新 `stats.rtcp`/`rtcp_sent_packets`/period/`rtp_since_last_report`；拆分累计 SR pc 与 per-interval 计数并冻结失败/hold/disable oracle；`stats.rtcp` 单写者 lane。 |
| A4-07 [MEDIUM] 快照新鲜度/heartbeat/挂机 cause | **已关闭** | v4.1 §3（`:70-94`）改为每 leg `_Atomic last_activity_ns` 到达即更新，deadline 直接 acquire 读或 `activity_query`，按 `elapsed_ms = /1e6` 与 `>` 对齐 legacy；heartbeat 默认改为 10ms（1..500），stats 全量快照仍按控制边界；明确 legacy 5s poll 与 fast ≤10ms 为有意 timing improvement；挂机 cause 映射明确。 |
| A4-08 [MEDIUM] 畸形/发送错误 oracle | **已关闭（契约级）** | v4.1 §6（`:270-287`）追加 RTP 有意偏离矩阵：5..11B/version!=2/CC-X-P/未知 PT/帧长不符的 legacy 透传 vs fast 丢弃、100ms 窗口 3 包触发 `DOWNGRADE_REQUIRED`、首包/中途降级过渡按矩阵 oracle；不再声称畸形流逐包相等；硬发送错误 `SOCKET_FATAL` 停止 pair 走 legacy hangup 并与 legacy 注入实际行为对照记录（差异需签字）。 |
| A4-09 [LOW] AUTOADJ 首次确认判定 | **未关闭（引入新阻断）** | v4.1 §2（`:46-52`）把条件改为要求真实源确认且 `AUTOADJ` 与 `RTCP_AUTOADJ` 均清除。但与当前 legacy 行为对照会出现两个问题：普通源地址等于 SDP 地址的确认路径 `auto_adj_used=0`、不调用 `set_remote_address`，且 `RTCP_AUTOADJ` 在 proxy 活跃路径/RTCP-off 下不会清除，导致默认通话永远无法通过复评；见 A4.1-02 [HIGH]。 |
| A4-10 [LOW] A coordinator 选择/lease | **已关闭（契约级）** | v4.1 §1（`:25-33`）定义 `CF_BRIDGE_ORIGINATOR` 优先、缺失/冲突按 UUID 字典序，记录 pair token，control wake + `coordinator-tick-ms=100` 刷新；lease TTL 与 B 接管/幂等流程明确。数值边界小问题见 A4.1-03。 |

### 2. 残余 Findings

#### A4.1-01 [HIGH] FAST_RELAY 下 hangup 的 `kill_channel(SIG_KILL)` 仍会经 `switch_core_media_kill_socket()` / `switch_rtp_kill_socket()` 关闭/ping lane 已接管的 socket

- **证据**：
  - v4.1 §1（`redesign-v4.1.md:9-15`）只对 `switch_rtp_break()` / `switch_core_media_break()` 做了 `media_plane_state != SESSION_OWNED` 的无 socket 重定向；v4.1 §4（`redesign-v4.1.md:180-183`）还允许 `QUIESCING/WAIT_RECLAIM` 下 session `channel hangup`，但未覆盖 hangup 的 kill-socket 路径。
  - 真实 hangup 路径：`switch_channel_perform_hangup()` 无条件 `switch_core_session_kill_channel(channel->session, SWITCH_SIG_KILL)`（`src/switch_channel.c:3452`，同一 hangup 处理在 `:3408-3455`）；sofia `sofia_kill_channel()` 的 `SWITCH_SIG_KILL/default` 分支调用 `switch_core_media_kill_socket()`（`src/mod/endpoints/mod_sofia/mod_sofia.c:1293-1303`）；`switch_core_media_kill_socket()` 调 `switch_rtp_kill_socket()`（`src/switch_core_media.c:13289-13300`）；`switch_rtp_kill_socket()` 在 `flag_mutex` 下清 `SWITCH_RTP_FLAG_IO`、调 `ping_socket()` 写 4 字节并 `switch_socket_shutdown()` RTP/RTCP fd（`src/switch_rtp.c:5851-5878`）；`switch_rtp_destroy()` 也再次走 `switch_rtp_kill_socket()`（`src/switch_rtp.c:5920-5959`）。`ping_socket()` 定义见 `src/switch_rtp.c:3669-3678`。
- **影响**：FAST_RELAY 通话一旦发生 channel hangup（正常挂机、对端 BYE、fault 兜底 hangup、quarantine 挂机），session 线程会立即 ping 并 shutdown lane 仍 poll/read/write 的 fd，绕过 `pair_quiesce/remove` ack 与 quarantine 的“fd 不关闭、延迟回收”约束；lane 可能收到 POLLERR/EBADF 或对同一 fd 读写竞态，破坏单写者和故障隔离。只修 `break` 不能闭合 A4-01。
- **修复建议**：
  1. 在 v4.1 §1 明确：`switch_core_media_kill_socket()` / `switch_rtp_kill_socket()`（以及 `switch_rtp_destroy()` 进入 kill_socket 前）同样检查 `media_plane_state`；非 `SESSION_OWNED` 时不取 `flag_mutex`、不 `ping_socket()`、不 `shutdown/close`、不修改 `SWITCH_RTP_FLAG_IO`/`ready`，只记录待处理 `WAKE_HANGUP/SOCKET_KILL_PENDING` 并走 coordinator `pair_quiesce/remove` 或 control wake（lane 健康时由 lane 停止收发并回交快照；lane fault/quarantine 时按 §6.4 延迟回收）。
  2. 明确状态转换只在 `pair_quiesce/remove ack`（或 quarantine 回收完成）之后由 session（或 lane 在安全点）执行真正的 legacy `switch_rtp_kill_socket()`/fd close；`switch_rtp_destroy()` 必须先验证 state 或 quiesce ack，禁止早关。
  3. 增加负向/故障测试：FAST_RELAY 下对端 BYE、本地 `switch_channel_hangup()`、`hangup` cause 注入、`QUIESCING/WAIT_RECLAIM` 时 hangup，断言 `ping_socket`/`shutdown` 不在 lane-owned 期间发生、lane 无 EBADF/POLLERR 误报、fd 仅回收点关闭一次。

#### A4.1-02 [HIGH] v4.1 的 AUTOADJ/RTCP_AUTOADJ 首次确认谓词与真实 legacy 路径不符，会让默认 proxy 通话永远无法进入 FAST_RELAY

- **证据**：
  - v4.1 §2（`redesign-v4.1.md:46-52`）要求：首次确认必须是“收到与 SDP 初始 `remote_addr` 不同且经 legacy `set_remote_address` 锁定的合法 RTP 源，或 `auto_adj_used` 由该确认路径置位”，并且“仅当 `AUTOADJ`、`RTCP_AUTOADJ` 均清除后才做一次 eligibility 复评；窗口自然过期/... → `LEGACY_PERMANENT`”。
  - 正常无 NAT 重绑定路径：当 RTP 源地址等于初始 SDP remote_addr 时，legacy 走 `else` 分支只打印 confirmed、清除 `AUTOADJ`、并显式把 `auto_adj_used` 置 0（`src/switch_rtp.c:8947-8956`），没有调用 `set_remote_address`，也不置 `auto_adj_used`；按 v4.1 字面条件该常见路径不算“真实源确认”，结果只能超时进入 `LEGACY_PERMANENT`。
  - `RTCP_AUTOADJ` 的清除路径：`switch_rtp_set_flag(AUTOADJ)` 会同时设置 `RTCP_AUTOADJ=1`（`src/switch_rtp.c:6131-6138`）；RTP 源确认分支（无论改址还是同址）只清除 `AUTOADJ`（`src/switch_rtp.c:8934-8940`、`:8952-8953`），不清除 `RTCP_AUTOADJ`；`RTCP_AUTOADJ` 只在 `read_rtcp_packet()` 的 RTCP 自动调整段清除（`src/switch_rtp.c:8315-8352`），而该函数在 `ENABLE_RTCP` 未置位时直接返回（`src/switch_rtp.c:8239-8241`），且 legacy proxy 活跃 RTP 路径会先 `SFF_PROXY_PACKET` `goto end` 跳过 RTCP 段（`src/switch_rtp.c:8719-8721`、`:9024-9041`）。因此 RTCP-off 通话以及 RTCP-on 但活跃流期间，`RTCP_AUTOADJ` 会长期保持置位。
- **影响**：默认配置下 proxy 媒体通常带 `AUTOADJ`（`src/switch_core_media.c:8765-8778`），v4.1 的两个条件叠加会使绝大多数普通无 NAT 呼叫与所有 RTCP-off 呼叫无法通过一次复评进入 FAST_RELAY，直接破坏阶段 1 主场景（包括 RTCP-off 验收矩阵和 2000/5000 calls 10x 目标）的覆盖率。这是修复 A4-09 时引入的新矛盾。
- **修复建议**：
  1. 在 legacy `rtp_common_read()` 增加显式确认标志（例如 `rtp_source_confirmed`/`source_confirm_epoch`）：同址确认分支（`:8952-8953`）与改址确认分支（`:8934-8940`）都置位，窗口自然过期/`RTP_BUG_ALWAYS_AUTO_ADJUST` 不置位；eligibility 复评以该标志 + `AUTOADJ` 清除为准，而不是要求“源地址不同 + set_remote_address/auto_adj_used”。
  2. 处理 `RTCP_AUTOADJ`：若 `ENABLE_RTCP` 未置位或首期排除 RTCP 设置，确认时同步清除/忽略 `RTCP_AUTOADJ`；若 RTCP 启用，明确由 RTP 确认一并清除 `RTCP_AUTOADJ`（或仅要求 RTP 侧确认、把 `RTCP_AUTOADJ` 纳入 RTCP-off/on 分支条件），避免依赖活跃代理流不会执行的 `read_rtcp_packet()`。
  3. v4.1 §2 明确 `rtcp_auto_adj_used` 的判定边界与清除时机（`src/switch_rtp.c:8335,8352`），并补 negative/positive oracle 用例：源==SDP、源变化/NAT、RTCP-off、RTCP-on 有/无 RTCP 包、窗口自然过期、`RTP_BUG_ALWAYS_AUTO_ADJUST`。

#### A4.1-03 [LOW] 配置/计数字段与遗留参数的几处数值/命名一致性缺口

- **证据**：
  - `rtcp_ring`：v4.1 §4（`redesign-v4.1.md:133-136`）写“嵌入式固定环 `rtcp_ring[4]`”，同句又写“容量配置 1..8”；固定数组 `[4]` 无法承载配置到 8（且 v4 §1.3 仍保留 `rtp-dataplane-rtcp-ring` 每 leg 4 + 共享池 256×2048B 的旧表，v4.1 只在本节覆盖未同步配置表）。
  - Coordinator lease：v4.1 §1（`redesign-v4.1.md:29`）写 `lease TTL = 3*control-timeout-ms（≥150ms）`；v4 §1.3 的 `control-timeout-ms` 范围 10..200、默认 50，故配置 10 时 `3*10=30ms < 150ms`，公式与括号下限冲突，且默认 100ms tick 与 150ms TTL 仅余 50ms 调度裕量。
  - `RTCP_EVENT_PENDING`：v4.1 §5（`redesign-v4.1.md:242-245`）把它列入持久 `fault_bits` 集合并要求“session 每次唤醒/命令/deadline 都检查”，而 §4（`:226-228`）用 `pending_bits` 合并唤醒；未定义 drain 后该 bit 的清除时机，易导致事件已消费后仍被当作持久 fault 反复触发检查。
- **影响**：实现者无法确定 ring 数组大小/配置上限与 v4 旧表取舍；极端 `control-timeout-ms=10` 会导致 TTL 低于文档承诺并在调度抖动下误判 A 消失；`RTCP_EVENT_PENDING` 持久位未清会导致重复唤醒/告警语义混乱。均非架构阻断。
- **修复建议**：统一把 ring 定义为 `rtcp_ring[8]`（按配置容量 1..8 使用，或上限明确为 4 并删除 1..8）；lease TTL 写成 `max(150ms, 3*control-timeout-ms)` 且 tick ≤ TTL/3（或默认 tick 50ms）；在 §4/§5 明确 `RTCP_EVENT_PENDING` 是 pending 唤醒位、drain 后由 session clear（acq_rel）还是属于 `fault_bits` 的持久状态位，并定义清除/重臂规则；同步 v4 §1.3 配置表标注由 v4.1 覆盖的项。

### 3. 第四轮复核结论

**Verdict：ACCEPT WITH CHANGES**

v4.1 已把 A4-02..A4-08、A4-10 的契约层残余收敛到位：max_missed 来源区分、精确 eligibility 哨兵/多流排除、RTCP 事件唤醒与 lane 单写者事务、last_activity 原子快照与 10ms 心跳、media bug 暂停态 INIT/挂链顺序、RTP 偏离矩阵与硬发送错误 oracle、coordinator 选择/lease 都已明确，且未触碰 Owner 10x 目标。

但仍有 **2 个 HIGH 阻断项** 需在阶段 1 编码前修订冻结：
1. **A4.1-01（HIGH，A4-01 残余）**：`switch_channel_perform_hangup()` 的 `kill_channel(SIG_KILL)` → `switch_core_media_kill_socket()` → `switch_rtp_kill_socket()` 仍会 `ping_socket` + `shutdown` lane 已接管的 fd；必须纳入 `media_plane_state` 无副作用重定向与 quiesce/remove ack 后再关闭。
2. **A4.1-02（HIGH，A4-09 引入新矛盾）**：AUTOADJ 复评要求“源地址不同 + set_remote_address/auto_adj_used”和“`AUTOADJ`、`RTCP_AUTOADJ` 均清除”，与同址确认（`auto_adj_used=0`）及 RTCP-off/proxy 活跃路径不清 `RTCP_AUTOADJ` 的真实代码不符，会导致默认通话无法进入 FAST_RELAY；需以显式源确认标志和 RTCP 开关分支修正。
3. **A4.1-03（LOW）**：`rtcp_ring[4]`/容量 1..8、lease TTL 下限、`RTCP_EVENT_PENDING` 清位语义等文档一致性补齐。

上述修复均不降低 10x 验收目标或改用 normal ticking 基线；结论按 Linux 2000/5000 calls 生产档 10x 口径给出。

---

## 第四轮复核（v4.2）

复核对象：`docs/review/media-dataplane/redesign-v4.2.md`（`v4.2 > v4.1 > v4 > v3 > v2`，只读；聚焦 A4.1-01..03 关闭状态及是否引入新 HIGH/MEDIUM 矛盾，不扩展范围）。Owner 口径：10x 不放宽、不降档。

### 1. A4.1-01..03 关闭状态

| 项 | 状态 | 说明 |
| --- | --- | --- |
| A4.1-01 [HIGH] hangup `SIG_KILL→kill_socket` 触碰 lane fd | **已关闭（契约级）** | v4.2 §1（`:9-22`）用 `flag_mutex` + `plane_state/generation` 线性化状态迁移；把 `switch_rtp_break`、`switch_rtp_kill_socket`、`switch_core_media_kill_socket`、`switch_rtp_destroy`、ping_socket 调用点统一纳入 state 检查，非 `SESSION_OWNED` 不 ping/shutdown/close fd/写 flags，只置 wake bit；shutdown/close 延迟到 quiesce/remove ack 后 `SESSION_OWNED` 执行，lane fault 转 quarantine。覆盖了 `src/switch_channel.c:3452` → `mod_sofia.c:1293-1303` → `switch_core_media.c:13289-13300` → `switch_rtp.c:5851-5878,5920-5959` 路径。 |
| A4.1-02 [HIGH] AUTOADJ/RTCP_AUTOADJ 阻塞默认通话 | **已关闭（契约级）** | v4.2 §1（`:30-47`）新增 `auto_adj_confirmed`，同址匹配清 `AUTOADJ`（含无 NAT、`auto_adj_used==0`）与异址阈值+`set_remote_address` 成功+清 `AUTOADJ` 都置 confirmed；窗口自然过期/`RTP_BUG_ALWAYS_AUTO_ADJUST` 不置位转 `LEGACY_PERMANENT`。`RTCP_AUTOADJ` 仅在 `ENABLE_RTCP` 时参与等待，RTCP 关闭时忽略；RTCP 开启时用 `auto_adj_confirmed && !AUTOADJ && (!RTCP_AUTOADJ || (rtcp_remote_addr != NULL && !rtcp_auto_adj_used))`，不要求先收 RTCP，覆盖同址/异址/RTCP-off/on/无 RTCP 包测试。与 `src/switch_rtp.c:6131-6138,8315-8352,8934-8956` 真实路径对齐。 |
| A4.1-03 [LOW] ring/lease/event-bit 文档一致性 | **基本关闭（余 1 项 LOW）** | `rtcp_ring` 改为按 leg 动态定长 `rtcp_ring[cap]`（1..8，默认 4）并计入预算（`:87-92`）；coordinator tick 默认 50ms、TTL=`max(3*control_timeout_ms, 2*tick+timeout)`（`:178-184`）；统一配置表补充 max-fds/key-ring/control-check/coordinator-tick/heartbeat（`:185-189`）。`RTCP_EVENT_PENDING` 在 v4.1 `fault_bits` 中的清位语义 v4.2 仍未显式写出（LOW，不阻断）。 |

### 2. 新发现 residual

#### A4.2-01 [MEDIUM] RTCP ring 释放时机/后续 session 读取互相矛盾，存在 UAF 契约歧义

- **证据**：v4.2 §3（`redesign-v4.2.md:87-95`）同时写了三句：
  1. “pair_add 预留，remove 且 ring 排空/丢弃后释放”；
  2. “quiesce 不等待 session drain（非阻塞 ack），remove 完成后 session 仍可读取 ring 中待处理事件”；
  3. “leg 内存延迟释放到 session drain/remove ack 或 quarantine 回收，若 session 已销毁则丢弃并计数”。
- **影响**：若按 (1) 在 remove ack 时释放 leg/ring 内存，而按 (2) session 在 remove 完成后仍读取 pending 事件，会直接 use-after-free；若实际想等 session drain 后释放，则需要明确的 session→lane/coordinator drain-complete 信号/引用协议，否则 lane 无法知道何时可安全释放（v4.1 原为“session 先 drain 再完成降级”，v4.2 改为非阻塞 quiesce 但未给出替代释放握手）。
- **修复建议**：冻结为明确生命周期：quiesce ack 仅停写不释放；remove 后 ring 进入只读 drain 状态并由 session 持有 ring 引用（或 session drain 完成后发 `ring_release(remove)` key 命令/完成回调），lane 收到该确认（或 heartbeat/quarantine 回收/session destroy 标记）后才释放 leg 内存；并说明 session 已销毁时的丢弃计数点，并加入“慢消费 session + remove + 并发 drain/销毁”的 TSAN/ASAN 测试。否则阶段 1 编码会出现 UAF 或释放顺序歧义。

### 3. 第四轮复核（v4.2）结论

**Verdict：ACCEPT WITH CHANGES**

A4.1-01、A4.1-02 两个 HIGH 已按真实代码路径闭合，A4.1-03 的 ring/lease 数值问题已修复（余 `RTCP_EVENT_PENDING` 清位语义 LOW）；未发现其他新 HIGH。仅新增 **A4.2-01 [MEDIUM]**（RTCP ring 在非阻塞 quiesce/remove 后的释放握手与“remove 后 session 仍可读”矛盾，存在 UAF 契约歧义）。按“无 HIGH/MEDIUM 阻断才直接 ACCEPT”的标准，先补清该释放协议（约一行契约）即可 ACCEPT，不影响 10x 口径。

---

## 第四轮复核（v4.3）

复核对象：`docs/review/media-dataplane/redesign-v4.3.md`（`v4.3 > v4.2 > v4.1 > v4 > v3 > v2`，只读；确认 A4.2-01 关闭与是否引入新 HIGH/MEDIUM）。Owner 10x 口径不变。

### 1. A4.2-01 关闭确认

- **A4.2-01 [MEDIUM] RTCP ring/leg 延迟释放与读取矛盾：已关闭（契约级）**。v4.3 §1（`redesign-v4.3.md:8-31`）改为每 leg `media_plane_leg_t` 独立 refcounted（lane active 1 + A/B session handle 各 1），内嵌 `rtcp_ring[cap]` 随 leg 对象分配；quiesce/remove ack 时 lane 只移出 poll 表、`active=false` 并释放 lane active 引用，**不释放仍被 session handle 引用的 leg/ring**；session 凭自身 leg ref 在 remove 后安全 drain，drain 完成/会话 destroy 时 release，最后 ref 归零才从独立 slab/pool 释放（不依赖已释放的 lane 全局 data pool）。同时冻结了 SPSC `head/tail` release/acquire 顺序、满条件 `head-tail>=cap`、overflow 计数 + fault bit、`pair_add` 失败逆序回滚与泄漏测试要求。v4.2 中“remove ack 即释放”与“remove 后 session 仍读取”的 UAF 歧义已消除。
- v4.3 §2（`:35-43`）额外把 coordinator heartbeat（仅 lease）与独占 fencing token 分离，owner 迁移用 CAS token+1、lane 校验 command token、旧 token 拒绝/心跳刷新校验；未发现相对于既有契约的新 HIGH/MEDIUM 矛盾。

### 2. 第四轮复核（v4.3）结论

**Verdict：ACCEPT**

A4.2-01 已通过 leg refcount + 延迟释放 + SPSC 序闭合，无新增 HIGH/MEDIUM 阻断；阶段 1 可按 v4.3 契约进入实现，10x 验收口径保持不放宽、不降档。
