# 协议与功能正确性独立审查：事件循环媒体数据面 10x 方案

- 审查对象：`docs/review/media-dataplane/redesign.md`（2026-12-15，基线 `831329c032`）
- 审查范围：RTP/RTCP 协议语义、eligibility 与动态回退、DTMF/CN/jitter/超时/统计归属、正确性 oracle
- 方法：只读对照 `src/switch_rtp.c`、`src/switch_rtp_pump.c`、`src/switch_core_media.c`、`src/switch_core_io.c`、`src/switch_ivr_bridge.c`、`src/switch_core_session.c`、相关单元测试与设计文档。未修改源码或设计文档。

## Findings

### F-01 [Critical] 同 codec 零拷贝 relay 的 RTP 头改写契约不完整，且与 legacy 语义不等价

- **证据**：`redesign.md` §3.1 step 3（“原地改 12 字节 RTP 头（输出 SSRC、seq/ts 偏移、PT/payload map、marker）”）、§3.3；`src/switch_rtp.c:9490-9575`（marker 由 `ts - last_write_ts` 与 10×ptime 判定，触发 `ts=0`、`SWITCH_RTP_FLAG_RESET`、`RTP_BUG_CHANGE_SSRC_ON_MARKER` 换 SSRC）、`src/switch_rtp.c:9621`（输出 SSRC）、`src/switch_rtp.c:9788-9790`（输出 seq 自增）、`src/switch_rtp.c:9900-9920`（send 失败回滚 seq）、`src/switch_rtp.c:1686-1710`（`get_next_write_ts`/线性 ts）、`src/switch_rtp.c:5208-5215`（初始随机 seq、SSRC）、`src/switch_rtp.c:10127-10212`（`RAW_WRITE`/pass-through 分支）、`src/switch_rtp.c:7503-7526`（CSRC/扩展头定位 `ebody`）、`src/switch_core_media.c:8666-8668`（默认 `RAW_WRITE` 与 `rtp_rewrite_timestamps` 开关）。
- **触发与影响**：
  - 设计把输出 seq/ts 描述为简单“偏移”，但 legacy 并不是固定仿射变换：默认 `RAW_WRITE` 下时间戳透传、仅 seq/SSRC 本地生成；开启 `rtp_rewrite_timestamps`/模块 flags 后改用本地时钟递增；marker 在源时间戳跳变、超时、CN 结束、DTMF 后、VAD/重入时被重新计算，且可能重置 ts 或更换 SSRC；发送失败时 seq 回滚。
  - 任何 RTP 丢包、乱序、重复、长静音、源 SSRC/时间戳切换、seq 65535→0 或 ts 2^32 回绕、DTMF/CN 插入、`rtp_bugs`（`NEVER_SEND_MARKER`、`CHANGE_SSRC_ON_MARKER`、`SEND_LINEAR_TIMESTAMPS`、`GEN_ONE_GEN_ALL`、`ACCEPT_ANY_PAYLOAD/PACKETS` 等）都会让远端看到错误的 marker、seq 间隙或时间戳跳变，触发远端 jitter buffer 重置/解码毛刺。
  - “改 12 字节头”没有定义 CSRC/扩展头/Padding bit 校验、最小长度（`rtp_header_len=12`，`switch_rtp.c:66`）、version 校验、payload 长度与 ptime 匹配、以及扩展头中可能携带的 SSRC/时间戳元数据；设计也未说明 fast relay 与 legacy `rtp_session->seq/ssrc/ts` 在回退时的状态一致性，若 fast relay 自选 SSRC，回退会令对端视为新流。
- **建议**：把 RTP 头改写定义成冻结的状态机（输入包校验、输出 SSRC/seq/ts/marker 规则、回绕算术、丢包/重复/乱序/不连续处理、发送失败策略、与 `rtp_bugs`/`RAW_WRITE`/`rtp_rewrite_timestamps` 的映射），明确只允许无 CSRC/无扩展/已知 PT/固定帧长或显式支持扩展的包进入快路径；每腿只允许一个 writer 拥有输出 seq/ts/SSRC/marker 状态；定义 fast↔legacy 状态继承（同一 SSRC/seq/ts 连续或明确重置并触发 marker）；不满足条件一律 legacy。

### F-02 [Critical] 收包校验、AUTOADJ、jitter buffer、乱序/重复/PLC/统计被快路径绕过

- **证据**：`redesign.md` §3.1 step 3、§3.3（会话线程只读快照）；`src/switch_rtp.c:6971`（`last_media` 更新）、`src/switch_rtp.c:7024-7116`（来源地址校验、DoS 注入检查、ICE/DTLS/STUN 识别）、`src/switch_rtp.c:7145-7190`（pt 合法性/`pmap` 校验、`DETECT_SSRC`）、`src/switch_rtp.c:7598-7735`（`switch_jb_put_packet`/`get_packet`、PLC、按 SSRC 重置 jb）、`src/switch_rtp.c:8877-8965`（AUTOADJ 来源地址/端口改写及窗口）、`src/switch_rtp.c:1798-1925`（`check_jitter`，flaws/burstrate/lossrate/MOS/error_log）、`src/switch_rtp.c:2095-2166`（`rtcp_stats` 用 `timer.samplecount` 计算 interarrival jitter 与扩展 seq）、`src/switch_core_media.c:2401`（`jitterbuffer_msec`/`jb_msec` 可启用音频 jb）。
- **触发与影响**：
  - 快路径“lane 直接收后转发”会绕过 legacy 的源地址验证与 AUTOADJ（默认在 `switch_core_media.c:8650` 附近对非 AVPF 通道开启）。在对称型 NAT 重绑定、SBC 端口迁移或攻击者伪造 UDP 源时，要么合法新源包被丢/状态错乱，要么伪造包被直接转发给对端，形成媒体放大/注入面。
  - 配置了 `jitterbuffer_msec`（或 `jb_msec`）的通道在 legacy 会重排、去重、丢弃过期包、用 PLC 补齐丢包；快路径直接按到达顺序转发且不去重，会向对端发送乱序/重复 seq，改变媒体时序与音质。
  - `check_jitter`/`rtcp_stats`/MOS/丢包率依赖会话线程逐包读取的 `timer.samplecount` 与到达时刻；快路径下会话不再逐包运行，`timer.samplecount` 不再推进，导致 RTCP RR 的 jitter/丢包区间、`flaws/MOS/burstrate/lossrate` 失真，且这些统计不能简单由“快照”恢复。
- **建议**：在 eligibility 中明确默认拒绝以下状态或补完整 lane 等价实现并逐项测试：(a) 音频 jitter buffer 启用（快路径至少首期禁止 jb）；(b) AUTOADJ 未结束/允许地址变化（首期建议排除，或引入 lane 侧地址验证与受控控制事件）；(c) 配置了 `rtp_bugs` 非默认、payload-map 严格校验外的任意包接受；(d) ICE/STUN/DTLS 数据包（首期 legacy fallback，见 F-05）。同时把丢包/乱序/重复/到达时刻的统计计算规则定义到 lane 与 session 的职责表中；如果 lane 不重排，必须明确这是与 legacy 的语义变化并写入 oracle，而不是宣称等价。

### F-03 [Critical] DTMF/RFC2833 与 CN/DTX 的检测、转发、注入及输出 seq/ts 单一写者未定义

- **证据**：`redesign.md` §3.2（“DTMF/RFC2833（如需要）”）、§3.3（“DTMF/放音触发时回退或走 lane 控制发送”）；`src/switch_rtp.c:690-925`（`handle_rfc2833`：packet offset、sanity、`in_digit_seq`/timestamp 校验、duration 累加、flip 处理）、`src/switch_rtp.c:9090-9130`、`src/switch_rtp.c:6224-6365`（`do_2833`：end 包重发 3 次、打包时长/seq/ts、digit 间隔）、`src/switch_rtp.c:2734-2760`（`AUTO_CNG` 在会话线程调用 `switch_rtp_write_manual` 写 CN 包）、`src/switch_rtp.c:9055-9130`（入向 CN/PT 13 → `SFF_CNG`）、`src/switch_rtp.c:5416,5424`（`recv_te`/`cng_pt`/`AUTO_CNG`）；`src/switch_core_media.c:3064-3068`（DTMF 入队 channel）、`src/switch_core_media.c:13316,13334`（出向 DTMF 入 RTP queue）；`src/switch_ivr_bridge.c:674-702`（`bridge_filter_dtmf`、`input_callback`、结束通话/转发 DTMF）、`src/switch_core_media.c:3210-3255`（交替 PT 触发重协商）。
- **触发与影响**：
  - 多数 SIP 通话都会协商 `telephone-event`；若快路径把 RFC2833 包当普通 payload 原样转发，会绕过 `handle_rfc2833` 的 digit 检测、`switch_channel_queue_dtmf`、`bridge_filter_dtmf`、`input_callback`（按键结束/转接）、DTMF 事件/CDR；同时保留源端 telephone-event PT、seq/ts/duration 语义与 end 包重发，目的端可能使用不同电话事件 PT，直接导致 DTMF 丢失/误识别/重复。
  - 若按设计把 DTMF 作为控制事件发给会话线程再“走 lane 控制发送”，则会话线程生成的 DTMF（以及 `AUTO_CNG` 的 CN 包）需要与 lane relay 共享输出 `seq/ts/SSRC/marker` 状态。当前 `do_2833`/`switch_rtp_write_manual` 直接修改 `rtp_session->seq` 与 `last_write_ts` 并直接发送；与 lane 并发写同一出向 leg 会出现 seq 重复/回退/乱序、marker 错位、DTMF 与音频交错顺序不确定，且破坏“热路径无锁”。
  - CN/DTX：legacy 入向 CN 被转换为 `SFF_CNG`，bridge 默认丢弃 CN（除非 `CF_ACCEPT_CNG`），出向 CN 由 `AUTO_CNG` 基于本地 `write_timer.samplecount` 生成；快路径若原样透传源 CN，会改变远端 PLC/统计/时间戳连续性；若丢弃，又需要 lane 或 session 生成替代 CN，设计均未定义。
- **建议**：先定义单一写者模型：`FAST_RELAY` 期间该 leg 的 RTP socket 写出、seq/ts/SSRC/marker 状态只归 lane，所有会话线程发起的 RTP 控制包（DTMF、CNG、其他 inject）必须通过 lane 控制队列，由 lane 按同一规则分配 seq/ts/marker 并计入统计。明确首期 eligibility：若通道存在 `recv_te`/`te`、`cng_pt`/`AUTO_CNG`、in-band DTMF 检测、`bridge_filter_dtmf` 或 `input_callback`，要么 lane 完整实现 RFC2833 解析/抑制/注入与 legacy 等价（含 end 包重发、duration、offset、timestamp wrap、marker），要么直接 legacy fallback。DTMF/CN 事件需定义顺序、去重与与音频的相对顺序。

### F-04 [High] PT/payload map 重映射与“同 codec”判定定义不足

- **证据**：`redesign.md` §2、§3.1 step 3（“PT/payload map”）；`src/switch_rtp.c:7145-7190`（`pmaps` 校验，否则丢弃/忽略）、`src/switch_rtp.c:10165-10178`（`frame->pmap->hash` 映射到对端 `recv_pt`）、`src/switch_rtp.c:9452-9505`、`src/switch_rtp.c:10035-10090`（PT/CNG/DTMF 选择）；`src/switch_core_media.c:3210-3255`（收到 alternate PT 时切换 `cur_payload_map` 并 `reset_codec`）、`src/switch_core_media.c:15003-15021`（`switch_core_session_transcoding` 仅比较 `impl_id` 与 `decoded_bytes_per_packet`）。
- **触发与影响**：
  - 两端同 codec 但协商 PT 不同是常态（如 PCMA 入 PT 8、出 PT 0；telephone-event 101/96；CN PT 13/custom）。设计没有给出“入向 PT→出向 PT”完整映射（媒体/DTMF/CN 分开）及更新机制；若 lane 只按 codec 名等同 PT，会把错误 PT 转发给对端；若收到未知 PT，legacy 会校验并忽略/触发 `reset_codec`，lane 则可能把非法/交替 PT 直接转发。
  - “同 codec”不等于可零拷贝：需同时比较 `impl_id`、`iananame`、fmtp（如 Opus 的 ptime/fec、G.729 变体）、`samples_per_second`/`actual_samples_per_second`、ptime/`codec_ms`、`decoded_bytes_per_packet`、channels、读写方向实现、每包 payload 长度、以及可变帧长/VBR/DTX（Opus）。设计只写了 benchmark 的 G.711 172B，没有给出首期允许 codec 白名单与不满足时的 fallback。
- **建议**：冻结 eligibility 的 codec 等价谓词（默认拒绝，首期只允许固定帧长白名单，如 G.711 A/U；Opus/VBR/DTX 明确不做）；为每腿维护显式的 `media_pt/recv_pt/te/cng_pt` 映射表并在 `route_add` 时校验完整、PT 变化只能通过 quiesce+fallback 更新；明确未知 PT、长度不匹配、alternate PT 的处理策略；在 oracle 中加入“同 codec 不同 PT/不同电话事件 PT/ptime 变化”的对照用例。

### F-05 [High] Eligibility 与动态回退触发条件未冻结，遗漏 hold/pause/mute/通道 flags/rtp_bugs/app 钩子，并与现有 pump eligibility 冲突

- **证据**：`redesign.md` §3.2（列举的退出触发仅有“re-INVITE、codec/PT 变化、录音/媒体 bug、转码、RTCP-MUX/DTLS/SRTP/ICE、会议/IVR/注入、挂机等”）、§7（“eligibility 与回退语义必须冻结；任何不确定场景走 legacy”）；`src/switch_rtp.c:2488-2539`（现有 `switch_rtp_pump_eligible` 仅排除 video/UDPTL/RTCP_MUX，明确允许 ICE/DTLS，和设计首期 ICE/DTLS fallback 矛盾）；`src/switch_ivr_bridge.c:513-520`（每轮重新判断 transcoding 并切换 passthru）、`src/switch_ivr_bridge.c:549-555,806-820`（`CF_HOLD`、`CF_LEG_HOLDING`、`CF_BRIDGE_NOWRITE`、`CF_ACCEPT_CNG`、`CF_SUSPEND` 等直接决定是否写入）、`src/switch_core_io.c:166`（`CF_HOLD` 直接返回 BREAK）、`src/switch_core_io.c:235-360`（媒体 bug/`SMBF_TAP_NATIVE_READ`/`SSF_MEDIA_BUG_TAP_ONLY`）、`src/switch_core_media.c:2401`（jitterbuffer）、`src/switch_core_media.c:8666-8668`、`src/switch_core_media.c:12777-12800`（HOLD/UNHOLD 只改 timeout/max_missed，不改 lane 路由）、`src/switch_core_media.c:15003-15021`（transcoding 定义）。
- **触发与影响**：
  - 通话中途 hold/unhold、mute/unmute、pause/unpause、`CF_BRIDGE_NOWRITE`、`CF_AUDIO_PAUSE_READ/WRITE`、`CF_SUSPEND`、`CF_ACCEPT_CNG` 等变化不会自动退到 legacy；lane 仍会持续双向转发，造成 hold 期间泄露对端音频、pause 无效、hold 超时语义错误。
  - 运行期通过 `uuid_record`/`record_session` 添加录音或任意媒体 bug（`switch_core_media_bug_add`）、启动检测类 app（silence/tone/speech/DTMF 检测）、进入 conference/IVR/playback/say、`bridge_generate_comfort_noise`、`bridge_filter_dtmf`、`bridge_pre_execute_app`、`exec_after_bridge`、`transfer`/`REFER`/pickup/`uuid_bridge` 等都会改变媒体路径；设计只给“等”字，没有注册/撤销机制，也没说明 bug 添加时如何同步停止 lane 转发并在回调看到媒体前完成 quiesce。
  - 现有 `switch_rtp_ice.c` 测试与 `switch_rtp_pump_eligible` 假定 ICE/DTLS 可由 pump 承载，设计首期却要求 ICE/DTLS/SRTP/RTCP-MUX 回退 legacy，若复用该 eligibility 会与测试及安全语义直接冲突。
- **建议**：产出一张权威且可执行的 eligibility 表（默认 deny，显式列允许项）：codec/PT/ptime/fmtp/impl 相等、双方非 hold/非 pause、无 media bug、无 jitterbuffer、无 AUTOADJ 争议、非 proxy/bypass、无自定义 `rtp_bugs`、无 in-band/out-of-band DTMF 特殊路径、非 conference/IVR/playback、非 SRTP/DTLS/ICE/STUN/RTCP-MUX/RTCP passthru、非 video/text/UDPTL/T38；并列出**所有**会使 eligibility 失效的通道标志、消息、API 和 app 入口，附运行时挂钩与必须的同步语义。新旧 eligibility 应拆分为两个函数，并明确现有 pump/ICE 测试的归属和迁移。

### F-06 [High] quiesce/route_remove/route_add 交接、在途包、generation、状态迁移与 IPv4/IPv6 fd 替换未定义

- **证据**：`redesign.md` §3.2（“socket 接入前完成 quiesce 和确认”“lane 排空并确认后恢复 legacy；使用 generation 防止旧 fd/旧事件复活”）、§7；`src/switch_rtp.c:2541-2600`（现有 pump attach/eligibility/日志）、`src/switch_rtp.c:2613-2660`（detach 与 pending 丢弃）、`src/switch_rtp.c:3753-3800`、`tests/unit/switch_rtp_reinvite.c`（`switch_rtp_set_remote_address` 在地址族变化时替换/关闭输出 fd 并 detach pump）、`src/switch_rtp.c:2305-2465`（当前 pump pop 的 staged 包在 detach 时可能被丢弃）、`src/switch_rtp_pump.c:349-440`（lane 持锁 recvmsg，detach barrier 逻辑）。
- **触发与影响**：
  - 触发：re-INVITE/UPDATE 改变 codec、PT、ptime、remote IP/port 或 IPv4↔IPv6 地址族；hold SDP 0.0.0.0/port 0；录音/媒体 bug 在通话中启动；DTMF/挂断与 route_remove 同时发生；路由控制命令与 poll 返回的旧事件并发；两条腿从不同 lane 迁移到同 lane（设计 §3.2 提到 `switch_media_leg.c` 的注册/迁移）。
  - 设计没有定义：(1) quiesce 后残留 SRTP/RTP/RTCP 包是丢弃还是交付 legacy（当前 pump detach 会丢 pending），丢弃是否导致 seq 间隙/需要 marker/计丢包；(2) 跨 lane TX 队列未发送包在 fallback 时如何排空，避免与新 writer 重复或乱序；(3) 新旧 writer 重叠窗口内是否可能双发；(4) `route_add`/`route_remove` 的 ack/屏障与 session 线程恢复读取的精确顺序；(5) fd 关闭/复用与 kqueue/epoll 已返回事件的 generation 校验、leg 对象 refcount 生命周期；(6) fast↔legacy 之间 SSRC/seq/ts/last_write_ts/DTMF/TX 统计/marker 状态如何交接；(7) 跨 lane 迁移时正在转发的包排序与状态搬移。
  - 触发后影响：UAF/double-close/向关闭或复用 fd sendto（延续 CWE-672 风险）、回退瞬间丢包/重复/乱序、seq/ts 跳变、远端 jitter buffer 重置、挂死或统计泄漏。
- **建议**：把交接协议写成状态机并强制顺序：控制面发起 quiesce → lane 停止接收/提交并排空已入队 TX（或明确丢弃策略）→ 发布带 generation 的状态快照（seq/ts/SSRC/last_ts/统计/last_rx）→ ack 后关闭旧路由/替换 fd（含 family 变化）→ 按需激活 legacy 或新 lane；定义残留包交付策略（建议可无损交接的队列，或明确 marker+丢包计数）；所有 fd 事件携带 generation 并在 lane 内校验；定义跨 lane 迁移与同 lane 配对的时机（仅在建桥/空闲时迁移，或完整冻结）；以 `switch_rtp_reinvite.c` 为模板补 active-traffic 下地址族/端口/状态交接 oracle。

### F-07 [High] RTCP 生成/接收/事件归属、快照一致性与控制事件队列的丢包/阻塞/重排未定义

- **证据**：`redesign.md` §3.2（“RTCP 包…低频写入会话线程控制事件队列”“控制面快照”）、§3.3（RTCP 生成/处理归会话定时）；`src/switch_rtp.c:1938-2040`（SR/RR/SDES 生成，`sr->ts = last_write_ts`、`pc/oc` 来自 outbound 统计）、`src/switch_rtp.c:2095-2166`（`rtcp_stats` 依赖 `timer.samplecount`/SSRC/seq）、`src/switch_rtp.c:2732-3120`（`check_rtcp_and_ice`：SR/RR 周期、SDES、PLI/NACK/FIR/TMMBR、AUTO_CNG、RTCP 发送与 `rtcp_interval`）、`src/switch_rtp.c:7840-8165`（`process_rtcp_report` 只处理 SR/RR、视频 FIR/PLI/NACK；BYE 仅按类型范围返回成功但无动作）、`src/switch_rtp.c:8177-8330`（`process_rtcp_packet`/`read_rtcp_packet`、RTCP auto-adjust）、`src/switch_rtp.c:2982-3000`（RTCP event）。
- **触发与影响**：
  - 快路径由 lane 改写了出向 seq/ts/SSRC 并直接发送，而 SR 的 RTP ts、packet count、octet count、SSRC 必须与实际发出的 RTP 流严格一致；若会话线程只读“最后统计快照”，无法保证与最后一次发送观测一致（跨线程非同步读写会出现 torn/inconsistent；TX 队列丢弃或批处理延迟时，session 计数的包可能并未发出）。RR 的 fraction lost/cumulative lost/jitter 基于入向 peer 原始 seq/SSRC/到达时间，设计未说明由 lane 计算还是 session 计算、使用哪个时钟。
  - `rtcp_stats` 依赖 `timer.samplecount` 和逐包处理时机，lane relay 后该时钟不再按包推进，interarrival jitter 与统计将失真（见 F-02）。
  - 控制事件队列设计只有“低频写入”，没有任何容量、优先级、丢失/阻塞/背压策略与顺序保证。若会话线程阻塞在应用/API、队列被 DTMF/统计事件填满或 RTCP 突发（复合包、多 RTP 流），可能静默丢弃 SR/RR/BYE/FIR/PLI/错误事件，导致对端 RTCP 统计/丢包反馈/视频请求（首期 video 已 fallback）失效；若队列无界则内存增长；若 lane 阻塞等待队列则违反热路径约束。
  - 事件重排/陈旧事件：route_remove 后的旧 RTCP/错误事件、RTCP 与 DTMF/CNG 的相对顺序、控制命令 ack 与事件的顺序都未定义。设计提到 RTCP-MUX、RTCP passthru、`fire_rtcp_events` 未在 eligibility 中排除；legacy 对 RTCP BYE 没有挂机动作，新设计不能自行改变或遗漏。
- **建议**：明确 RTCP 仍由会话线程按固定定时器（不依赖媒体包读）生成/处理，但所需出向状态由 lane 以 seqlock/版本化快照原子发布，定义快照字段与“发送成功”计数口径（只计实际 sendto 成功的 RTP；丢弃单独计数并传递到统计/验收）；入向 RR 统计由 lane 按原始入向头与单调时钟维护，或明确 session 经高频事件维护的成本。把 RTCP 接收路径定义为独立、容量充足/有优先级的队列，溢出策略与计数显式可见（不得与普通统计/DTMF 混用单一可丢队列），定义重启/路由切换后的 generation 过滤与 FIFO 顺序；明确首期排除 RTCP passthru/RTCP-MUX/RTCP event/AVPF，BYE 保持 legacy 无动作语义并加测试。

### F-08 [High] 统计、丢包检测、媒体超时、挂机原因与 CDR 的归属不可按当前设计实施

- **证据**：`redesign.md` §3.3（“超时检测（读取 lane 统计快照里的 last_rx/last_tx）”“统计快照”）、§7；`src/switch_rtp.c:8364-8382`（`check_timeout` 比较 `last_media` 与 `media_timeout`，执行 `execute_on_media_timeout` 并 `SWITCH_CAUSE_MEDIA_TIMEOUT`）、`src/switch_rtp.c:6971`（任意收到字节更新 `last_media`）、`src/switch_rtp.c:8805`（收到 RTCP 也会 `reset_media_timer`）、`src/switch_rtp.c:2855-2882`（`switch_core_media_read_frame` 超时/打断逻辑）、`src/switch_rtp.c:2897-2950`（`max_missed_packets`/`rtp_timeout_sec` 计算）、`src/switch_rtp.c:8683-8768`（poll 超时累计 `missed_count`、`ret=-2`）、`src/switch_rtp.c:1798-1925`（flaws/bad_stream/MOS/error period）、`src/switch_rtp.c:10230-10250`（`switch_rtp_get_stats` 调 `do_mos`）、`src/switch_rtp.c:3653-3660`（`switch_rtp_reset_media_timer`）、`src/switch_core_media.c:12777-12800`（HOLD/UNHOLD 切换 `media_hold_timeout` 与 `max_missed_hold_packets`）。
- **触发与影响**：
  - legacy 的媒体超时不是简单的“last_rx 超时”：`last_media` 在收到 RTP/RTCP/STUN/DTLS 等任意包时更新（`read_rtp_packet`），RTCP 成功读取还会 `reset_media_timer`，且只有特定读取循环分支/`poll` 失败/`missed_count` 才触发 `check_timeout`；hold 时还会切换到 `media_hold_timeout` 与 `max_missed_hold_packets`。设计没有定义 lane 以什么事件更新 `last_rx/last_tx`、是否把 CN/DTMF/RTCP/STUN 计入、单/双向流中只收不发或只发不收如何判定、hold 超时、`max_missed_packets` 的“非音频包”计数规则，以及会话线程如何在不读包的情况下以正确精度/延迟唤醒并执行 `execute_on_media_timeout` 与挂机原因。
  - 挂机原因：media timeout (`SWITCH_CAUSE_MEDIA_TIMEOUT`)、`max_missed_packets` 返回 `-2`、`switch_rtp_read` 的 `TIMEOUT/GENERR`、poll 失败 `-1`、socket 错误、SRTP/DTLS 错误 (`SRTP_READ_ERROR`) 等在 legacy 中映射到不同返回路径和 bridge 退出/挂机原因；设计仅提“socket 错误”和“超时相关快照”，没有原因映射表，容易把媒体超时挂成正常挂机或漏挂。
  - 统计字段（inbound/outbound packet/raw/media/dtmf/cng/raw bytes、jb_packet_count、flaws、MOS、rtcp numbers、`last_write_ts`、`queue_delay`、`last_write_samplecount`）当前散落在读/写/定时路径；快路径下无锁读快照与 `switch_rtp_get_stats`/CDR/事件线程并发，会读到不一致快照；`do_mos` 仍在 `switch_rtp_get_stats` 中修改共享结构，存在数据竞争。
- **建议**：建立统计/超时归属表：lane 维护原始收/发计数、时间戳（单调时钟）、丢弃/错误计数和 per-direction `last_rx_wall`/`last_activity`；定义快照发布方式（seqlock/双缓冲/原子版本号）及读取点；明确 `last_media` 更新事件集（含 RTCP/DTMF/CN/hold 规则）、hold 状态如何通知 lane、超时检查周期与唤醒 deadline、`max_missed_packets` 等价判定、所有 socket/SRTP/媒体超时到 `switch_channel_hangup` 原因的完整映射，以及 CDR/统计事件由哪个线程在何时读取一致快照。

### F-09 [Medium-High] 阶段 3 录音/媒体 tap 与 FreeSWITCH 媒体 bug 语义及 lane 隔离冲突

- **证据**：`redesign.md` §2 非目标 / §3.4（lane 内维护 tap 列表，per packet copy 到 batch/ring，lane 内 sink 批量写文件/编码，不唤醒会话线程）；`src/switch_core_io.c:235-360`（读帧路径调用媒体 bug，支持 `SMBF_TAP_NATIVE_READ`/CNG/编码字节校验）、`src/switch_core_io.c:646-760,878-930`（写帧路径媒体 bug）、`src/switch_core_media.c:14823-14895`（视频 bug 处理）、`src/switch_core_media.c:15209-15265,15473-15535,16161-16207`（bug 暂停/应答/裁剪/刷新）、`src/switch_ivr_bridge.c:467-506`（`bridge_generate_comfort_noise` 产生 L16 静音帧）、`src/switch_core_media.c:2803-3350`（解码/重采样/时序/媒体 bug 前置）。
- **触发与影响**：
  - FS 录音 tap 不是“复制原始 RTP payload”即可等价：bug 回调看到的是经会话编解码/重采样/时序修正后的帧（或显式 native encoded 帧），有读/写方向、`SMBF_TAP_NATIVE_READ/WRITE`、暂停/应答标志、并发 bug 列表、stop_time、文件轮转/追加、立体声混音、录音期间 codec/DTMF/CNG 事件顺序等语义。设计要求 lane 内自行编码/写文件，既难以复现这些语义，也会让录音与业务层（`uuid_record`、`record_session`、`eavesdrop` 等）的状态机脱节。
  - lane 内同步写文件/编码会阻塞该 lane 上所有 leg 的收发包，违反 §3.1“热路径不可阻塞”；tap 列表动态增删还需要跨线程同步/refcount，与“lane 独占 leg 状态”冲突。
  - 阶段 1/2 若 bug 可运行期添加而未在第一包前撤销快路径，bug 会漏帧或看到错误方向/顺序的帧。
- **建议**：首期把任何 `session->bugs != NULL`、`SSF_MEDIA_BUG_TAP_ONLY`、录音/检测类 app、`bridge_generate_comfort_noise` 等全部列为强制 legacy fallback，并在 bug 添加/移除 API 处做同步 quiesce 钩子（在回调收到媒体前完成降级）；阶段 3 若继续做 lane tap，必须单独冻结 tap 帧/时序/方向/编解码/文件切换/错误处理契约，使用独立异步 I/O 线程与有界队列（不得阻塞 lane），并以与 legacy 录音逐字节/逐帧对照及 bug 动态生命周期作为验收前提；否则建议长期保留 recording 走 legacy。

### F-10 [Medium] 跨 lane TX 队列/包池丢弃、发送失败与出向 seq 连续性语义未定义

- **证据**：`redesign.md` §3.1 step 3-6（跨 lane SPSC TX 队列、按批唤醒、packet pool、热路径无锁）；`src/switch_rtp.c:9912-9922`（legacy 发送失败时 `seq -= delta` 回滚，保持对端无假间隙）、`src/switch_rtp_pump.c:445-520`（现有 TX drain：`sendto` 失败只计 `tx_drops`，包已出队不再重试）、`src/switch_rtp.c:10308-10370`（`switch_rtp_write_raw`）与 `src/switch_rtp.c:2253-2295`（TX offload）。
- **触发与影响**：
  - 跨 lane 队列满、packet pool 耗尽、目标 lane 批处理延迟、`sendto` 返回 `ENOBUFS/EAGAIN/EINTR` 或对端不可达时，如果 lane 在入队前就分配并递增出向 seq，丢弃包会在对端看到 seq 间隙（被当作网络丢包，RR 统计与 PLC 触发）；如果发送失败后回滚 seq，则后续队列中已经排队的包 seq 需要重写，跨 lane/批量路径复杂。设计没有给出池耗尽/队列满时的非阻塞丢弃策略、seq 分配时机（发送提交时还是入队时）、丢弃计数与 RTCP/统计口径、以及 `sendto` 阻塞风险（lane 不能 sleep/block，但 UDP `sendto` 仍可能阻塞或返回错误）。
  - 跨 lane 按批唤醒时，同一 leg 的包必须保持 FIFO；若源 lane 同时处理两个方向的 leg 或多个源 lane 向同一目标 lane 投递，需明确队列归属（每 (src leg, dst lane) 还是每源 lane 单队列）以避免队头阻塞和乱序。设计只写“每 lane SPSC TX 队列”，未说明多源 leg 汇聚时是否仍为 SPSC。
- **建议**：冻结 TX 路径契约：每方向严格 FIFO；seq/ts/SSRC 在 packet 实际提交发送时分配或在丢弃时明确不回滚并纳入丢包计数与统计；队列/包池上限、抢占/丢弃策略、回收顺序（发送完成才回收 buffer）与背压不存在时的丢弃观测写清楚；`sendto` 使用非阻塞发送并定义 `EAGAIN/ENOBUFS/EINTR` 处理与 retry/drop 语义；若多源 leg 共享目标 lane，证明队列是 MPMC 安全或改为每连接队列。oracle 需覆盖队列满、池耗尽、`sendto` 失败、目标 lane 慢/停止、跨 lane churn。

### F-11 [Medium] 正确性 oracle 设计不足，缺少对抗性用例与可证伪的等价判定

- **证据**：`redesign.md` §5 阶段 0（“建 production-faithful 基准 + 正确性 oracle”）、§6（“验证输出包与 legacy 的 payload/header/DTMF/RTCP 一致性”“丢包/乱序/重复不高于基线”“churn 无泄漏/UAF/死锁”）、§7；现有测试仅覆盖泵的 RX/TX 基础行为与 detach/ICE/RTCP 调整：`tests/unit/switch_rtp_pump.c`、`tests/unit/switch_rtp_reinvite.c`、`tests/unit/switch_rtp_ice.c`、`tests/unit/switch_rtp_rtcp_adjust.c`、`tests/unit/switch_rtp_pcap.c`。
- **触发与影响**：
  - “输出与 legacy 一致”没有定义比较口径：SSRC/初始 seq/ts 是随机或地址相关，必须定义归一化或语义比较（payload 字节、PT 映射、seq 增量、ts 偏移/复位、marker 位置、SSRC 恒定性、DTMF digit 事件与持续时长、RTCP 字段关系、统计/挂机原因），否则 oracle 不可实现或过于宽松。
  - “丢包/乱序/重复不高于基线”不是可证伪协议判据：未定义测量点（对端 socket/网卡/trace）、同一注入条件下的逐包对照、容差及统计窗口；调度噪声可掩盖或伪造结论。
  - 缺少关键对抗性场景（至少）：
    1. **RTP 边界**：seq 65535→0、ts 2^32 回绕；源 SSRC 变化、ts 跳变/回退、长静音后重新说话（marker）；重复、乱序、迟到、突发丢包、源端口漂移（AUTOADJ）、伪造源地址；短包（<12B/非 v2）、畸形 CC/X/P/长度、扩展头/CSRC、超大包截断、未知 PT、alternate PT、ptime/payload 长度不匹配；Opus/VBR/DTX 被正确拒绝。
    2. **DTMF/CN**：RFC2833 offset 4 字节、重复/乱序/end 包丢失、duration/timestamp 0xFFFF 翻转、end 包三连发、`bridge_filter_dtmf`/`input_callback` 按键挂机、DTMF 与音频交错、CNG 入/出、`CF_ACCEPT_CNG`、静音抑制、DTMF 期间 hold/切换。
    3. **动态状态机**：re-INVITE 同/异 codec、PT 变化、ptime 变化、remote IP/port 同族与 IPv4↔IPv6 切换、hold/unhold 各种 SDP 方向（sendonly/recvonly/inactive/0.0.0.0）、mute/pause/`CF_BRIDGE_NOWRITE`/`CF_SUSPEND`、transfer/REFER/pickup、桥接重入、通话中开始/停止录音与媒体 bug、`uuid_record`、conference/IVR/playback/say、双方同时挂机、在 route_add/remove 边界注入包、快速 churn（5000 路/1000 路与单路均覆盖）、跨 lane 迁移与同 lane 配对。
    4. **资源/并发**：TX 队列满、packet pool 耗尽、控制事件队列满、RTCP 突发/队列阻塞、session 线程被阻塞 app 卡住、目标 lane 停止/重启、`sendto` 失败、fd 复用与陈旧 poll 事件、detach 与 `recvmsg` 并发、ASAN/TSAN/valgrind 无 UAF/泄漏/死锁、假时钟下 timeout 精确触发。
    5. **RTCP/统计/挂机**：注入丢包/乱序验证 SR 的 `ts/pc/oc/SSRC` 与实际发出的 RTP 严格一致、RR fraction/cumulative lost/jitter 正确、RTCP interval、RTCP BYE 保持 legacy 无动作、排除 RTCP-MUX/passthru/events、SR 事件与统计快照一致；静音/单向流/RTCP-only 下 `MEDIA_TIMEOUT` 原因、hold timeout、`max_missed_packets`、socket/SRTP 错误挂机原因、CDR 值与 legacy 对照。
    6. **Negative eligibility**：对每个不允许场景断言不会进入 `FAST_RELAY`（或进入后立即降级），且 legacy 行为逐包/逐事件等价。
- **建议**：在阶段 1 编码前把 oracle 写成可执行的契约测试（真实 `libfreeswitch` + 真实 UDP socket + 可控注入/时钟），采用“同一输入流分别跑 legacy 与 fast 路径，按归一化语义逐包/逐事件比对”的方式；用确定性丢包/乱序/重复注入代替“统计上不高于基线”；明确退出码/失败阈值与覆盖矩阵；把上述对抗性用例列为阶段 1/2 门禁，并将 §6 判据 3 改写为可测量、可复现的协议一致性判据。

### F-12 [Low] 文档局部表述互相矛盾/待冻结项会直接诱发实现分叉

- **证据**：`redesign.md` §2 明确“DTLS/SRTP/ICE/RTCP-MUX 快路径首期回退 legacy”，但 §3.1/§3.2 仍把 ICE/DTLS 作为固定退出触发且未在 eligibility 中排除；§3.2 写 DTMF“如需要”上报控制事件、§3.3 又写“DTMF/放音触发时回退或走 lane 控制发送”，没有单一写者定义；§3.1 “热路径无锁/无每包原子”与 §3.2 控制面/统计/快照“通过控制邮箱串行或 RCU/epoch 发布”之间的内存序、可见性和队列容量未落成接口；`src/switch_rtp.c:2537-2539` 现有 pump 注释明确 ICE/DTLS 支持，与设计首期 fallback 冲突；§7 列出的“待评审点”实质上是阶段 1 前置契约，而不是可以带进实现的开放问题。
- **触发与影响**：不同实现者会对“快/慢路径边界、谁写 socket、DTMF 是否上报、ICE/DTLS 是否可快路径”做出相反实现，导致后续测试/性能报告不可比或安全路径被绕过。
- **建议**：在进入阶段 1 前把 §7 的开放点收敛为版本化的设计契约（eligibility 表、RTP/DTMF/CN 写者与状态机、事件队列接口、交接时序、统计/超时 schema、oracle 对照规则），并删除/澄清与首期 non-goal 冲突的描述；设计文档中明确现有 pump/ICE/DTLS 行为与新 fast relay 的关系及测试迁移策略。

## Verdict

**ACCEPT WITH CHANGES**

方向（lane 内完成同 codec RTP relay，会话线程负责控制/信令/RTCP/定时/统计）有明确收益，但当前文档的协议契约、eligibility、交接时序、RTCP/事件队列与 oracle 尚未达到可实现且可验证的冻结程度；其中 F-01/F-02/F-03 为阻断性正确性问题，若直接进入阶段 1 实现，无法保证与 FreeSWITCH 既有 RTP/RTCP/DTMF/统计/挂机语义等价，也无法证明“不降低正确性”。

### 首期必须修改项（进入阶段 1 实现前）

1. **冻结 RTP 头改写与单写者契约（F-01/F-04）**：定义输入校验、输出 SSRC/seq/ts/marker/PT 状态机、回绕/不连续/丢包/重复/乱序/发送失败/重置规则、CSRC/扩展/Padding 处理、codec 与 PT 等价及 PT 映射表、fast↔legacy 状态继承规则；首期只允许固定帧长白名单 codec，其余 legacy。
2. **冻结权威 eligibility 与动态降级触发（F-02/F-05/F-09）**：默认 deny；至少排除 jitter buffer、AUTOADJ/源校验未决、ICE/STUN/DTLS/SRTP/RTCP-MUX/RTCP passthru/RTCP events、video/text/UDPTL/T38、transcoding、proxy/bypass、hold/pause/mute/CF 标志、任何 session->bugs 与录音/检测/会议/IVR/放音、自定义 `rtp_bugs` 等；列出所有运行期入口及同步降级钩子；新增独立 eligibility 函数并明确旧 pump ICE/DTLS 测试归属。
3. **冻结 DTMF/RFC2833 与 CN/DTX 语义（F-03）**：首期要么 lane 完整实现与 legacy 等价的 RFC2833 检测/抑制/注入、duration/timestamp/end 包/offset/marker 语义并把 DTMF 纳入 lane 单一写者队列，要么所有存在 `recv_te/te`、`cng_pt/AUTO_CNG`、in-band DTMF 的通道走 legacy；禁止会话线程与 lane 并发写同一 leg 的 seq/ts/SSRC。
4. **冻结 quiesce/route_remove/route_add 交接与 IPv4/IPv6/fd 替换协议（F-06）**：明确在途包与 TX 队列排空策略、ack/generation 屏障、旧 fd 事件过滤、leg 生命周期、状态快照交接、跨 lane 迁移/同 lane 配对时机，并覆盖 active-traffic 下地址族/端口切换与 route 边界注入测试。
5. **冻结 RTCP/控制事件队列与统计/超时/挂机归属（F-07/F-08/F-10）**：定义 RTCP 生成所需原子快照（与真实已发送 RTP 一致）、RTCP 入向队列的容量/优先级/溢出策略/顺序/generation；定义 TX 队列满、包池耗尽、`sendto` 失败时的 seq 与丢包口径；定义统计快照 schema、媒体/保持超时判定事件集与超时/错误到挂起原因的映射。
6. **先落可证伪的正确性 oracle 与对抗性矩阵（F-11）**：把 legacy 与 fast 路径的归一化逐包/逐事件对照、上述对抗性用例、ASAN/TSAN/假时钟/确定性丢包注入作为阶段 1 门禁；改写“丢包/乱序/重复不高于基线”为非歧义判据。
7. **阶段 3 tap 契约暂缓并隔离（F-09）**：在录音/媒体 bug 动态生命周期、帧/编解码/时序等价与 lane 非阻塞 I/O 契约冻结前，明确录音与任何 media bug 永远走 legacy；阶段 1/2 任何 bug 添加/移除必须在首包处理前同步完成降级。

## 第二轮复核（v2）

复核对象：`docs/review/media-dataplane/redesign.md` v2（2026-12-15，基线 `831329c032`）。对照第一轮 F-01..F-12 逐条核对 v2 文本及仓库现有实现（`src/switch_rtp.c`、`src/switch_core_media.c`、`src/switch_ivr_bridge.c`、`src/switch_core_io.c` 及相关测试）。

### F-01..F-12 关闭状态总表

| 编号 | 状态 | 复核结论与残留 |
|---|---|---|
| F-01 RTP 头改写契约 | **部分关闭** | v2 §5.1 增加了 SSRC/seq/ts/PT/marker 映射原则、回绕、成功发送才推进 seq、route_remove 状态继承，且 §3.1/§2.1 排除 CSRC/扩展/Padding/多路复用流。但：① 参考模型“proxy_media 同 codec relay”与普通 bridge legacy 行为并不等价（见 V2-01）；② 发送失败 seq 语义与 legacy `proxy_media` 分支实际行为冲突（见 V2-01）；③ timestamp/marker 仍是“按参考模型保持/偏移固定”占位，未给出不连续、源 SSRC/ts 跳变、marker 重算/重置的逐字段表；④ 非法包严格丢弃与 legacy proxy 行为差异未冻结。 |
| F-02 收包校验/AUTOADJ/jitter/PLC/统计 | **部分关闭** | §2.1/§3.2/§5.1 明确源地址锁定、AUTOADJ/jitter buffer/源漂移首期 legacy，输入校验增加。仍有：AUTOADJ 默认在典型通道上开启，eligibility 时机/判定未定义（V2-02）；`check_jitter`/`rtcp_stats` 的 flaws/MOS/burstrate/lossrate/inter_jitter 替代算法和 RR 归属未冻结（V2-03/V2-04）；“每包校验源地址”只写了注册时锁定，需明确逐包比较。 |
| F-03 DTMF/RFC2833 与 CN/DTX | **首期关闭（阶段 2 待定）** | §2.1 与 §5.2 明确首期排除 `recv_te/te`、`cng_pt/AUTO_CNG`、带内 DTMF、DTMF 注入/回调；§5.2 确定阶段 2 lane 单写者方向。残留：需把 `dtmf_type`/`CF_LIBERAL_DTMF`/`bridge_filter_dtmf`/`input_callback`/`bridge_generate_comfort_noise`/运行时 `switch_rtp_set_telephony_event`/`switch_rtp_set_cng_pt`/`send_dtmf` 全部纳入 eligibility 与运行时钩子；典型 SDP 常协商 telephone-event，首期排除会使大量生产呼叫走 legacy，必须纳入基准/负向用例（V2-02/V2-06）。 |
| F-04 PT/payload-map/codec 相等性 | **基本关闭（首期）** | §2.1 限定 PCMU/PCMA 固定帧长白名单、相同 clock/frames-per-packet、相同 PT/ptime；§3.2/§5.1 未知 PT/PT 变化立即 quiesce 降级，PT 固定映射。残留：需明确比较 `cur_payload_map->pt`/`recv_pt`/两方向 PT、每包 payload 长度必须等于固定帧长，以及 G.711 静音/零 payload 的处理（V2-06/V2-07）。 |
| F-05 Eligibility/动态回退 | **部分关闭** | v2 §2.1 新建独立 `switch_media_plane_eligible`、默认 deny、列明大多数排除项，并给出 re-INVITE/PT/codec/ptime/hold/transfer/bug/录音/地址族变化同步 quiesce 钩子；pump 互斥。仍缺：AUTOADJ 默认/判定时机（V2-02）；若干 bridge 标志、通道变量、回调与运行期入口未显式列入（`CF_HOLD_ON_BRIDGE`/`CF_LEG_HOLDING`/`CF_AUDIO_PAUSE_READ/WRITE`/`CF_PROXY_MODE`/`bypass_media_after_bridge`/early media/`bridge_filter_dtmf`/`input_callback`/`bridge_pre_execute_app`/`exec_after_bridge`/`transfer_after_bridge`/`rtp_rewrite_timestamps`/`rtp_pass_codecs_on_reinvite`/`dtmf_type`/`rtp_liberal_dtmf`/`execute_on_media_timeout`/`media_timeout`/`jitterbuffer_msec` 等）（V2-06）；“自定义 rtp_bugs”需覆盖自动/默认产生的 `rtp_bugs`；`audio_bridge_thread` FAST_RELAY 等待模式的唤醒来源、`read_frame_count`/`CF_MEDIA_ACK`/private event/消息/DTMF 队列/answer timeout 等价清单尚未落表（V2-06）。 |
| F-06 quiesce/交接/fd/地址族/迁移 | **部分关闭** | v2 §3.1 取消首期跨 lane 和活跃迁移；§3.3/§4 增加 pair 原子切换、唯一 socket 所有者状态机、generation、lane ack、快照交接、quiesce 超时。残留：① 在途包“排空/按策略处理”及 flood 下“计数、marker 或明确接受 seq 间隙”仍未二选一冻结；② pair 事务由两个 session 线程发起时的事务归属/锁序/同时 hangup/transfer/re-INVITE 竞争未定义；③ 未定义 socket `O_NONBLOCK` 在 SESSION↔LANE 所有权切换时如何保存/恢复（现有 pump 用 `MSG_DONTWAIT` 保持调用者 socket 模式，见 `switch_rtp.c:2580` 附近）；④ 未明确 `sock_input == sock_output` 别名 fd、混合 IPv4/IPv6 pair 以及 RTCP socket 的 fd 表/所有权（V2-05）；⑤ 快照回交字段未列全（`last_write_ts`、seq/ts/ssrc、统计等，见 V2-05）。 |
| F-07 RTCP/事件队列 | **部分关闭** | v2 §5.3/§5.4 明确 RTCP 仍由会话固定定时器生成、SR 仅取成功发送观测、RR 由 lane 按原始入向头维护或排除、高优先级 FIFO 带 generation 队列、溢出计数+错误/降级而非静默、排除 RTCP-MUX/passthru/events/AVPF、BYE 保持 legacy 无动作。残留：① RR 由 lane 还是排除仍未决（V2-03）；② §4 共享字段 ownership 表漏列 `rtcp_sock_input/rtcp_sock_output`、`stats.rtcp`、`rtcp_frame`、`rtcp_from_addr` 等，lane 是否 poll RTCP fd、session 写 RTCP socket 与 lane poll 同 fd 的并发/非阻塞模式未定义（V2-03）；③ 快照未定义丢包/抖动/到达时间算法与时钟基准，SR SSRC/ts 与会话线程 `rtp_session->ssrc` 关联未写明；④ 队列溢出时“绝不静默丢 SR/RR/BYE”与“丢弃计数+降级”的先后语义、容量/唤醒无丢失、关键 quiesce 命令在邮箱满时如何保证不丢仍不具体（V2-03/V2-08）。 |
| F-08 统计/丢包/超时/挂机/CDR | **部分关闭** | v2 §5.3 增加 `last_activity`、seqlock/双缓冲一致快照、禁止并发写 shared stats、固定周期超时检查、挂机原因映射要求。残留：`last_activity` 事件集仍是“有效 RTP/RTCP 等”（legacy `read_rtp_packet` 对任意收到字节更新、RTCP 成功另 `switch_rtp_reset_media_timer`，见 `switch_rtp.c:6971,8805,3653`）；`max_missed_packets` 在无逐包 read 后如何等价计算未定义；超时检查周期“如 20ms/100ms”未冻结、与 legacy ticking/no-tick/relay 5s poll 的精度差异未说明；挂机原因仅列举未给完整表；`check_jitter`/MOS/burst/MOS/period_packet_count 等统计与 `execute_on_media_timeout` 归属未落 schema（V2-04）。 |
| F-09 录音/媒体 tap | **首期关闭（阶段 3 待定）** | §2.1/§8 明确阶段 1/2 所有 `session->bugs`/录音/检测/放音/会议/IVR legacy，bug/录音 API 同步 quiesce，阶段 3 独立 sink 线程不阻塞 lane。残留：bug 增删 API 与 lane route_remove 的阻塞等待/加锁顺序需定义以免死锁；阶段 3 tap 契约仍未冻结，只能作为后续独立评审门禁（V2-07）。 |
| F-10 跨 lane TX/丢弃/发送失败 | **首期关闭（残留发送失败语义）** | §3.1 首期无跨 lane，消除 MPMC/跨 lane 队列问题；§3.2 step 5 非阻塞 sendto、失败不推进 seq/统计、drop 计数、不重试；§6 pool 耗尽丢弃计数不阻塞。残留：`sendto` 失败“未分配的 seq 不得消耗”需定义候选 seq 提交点；与 legacy `proxy_media` 分支先 `++seq` 且失败不回滚的实现不一致，交由 oracle 冻结（V2-01）。 |
| F-11 正确性 oracle | **部分关闭** | §9/§10 大幅扩展：归一化逐包/逐事件对照、真实 `libfreeswitch`/路径证明、假时钟/可控注入、对抗用例、ASAN/UBSAN/TSAN/fuzz、negative eligibility。残留：归一化 schema 仍抽象；缺少按 proxy_media 与普通 bridge 两条 legacy 路径分别对照；缺发送失败/畸形包差异预期、AUTOADJ/telephone-event/CN 默认配置负向、混合 IPv4/IPv6 pair、bridge wait/消息唤醒等价、RTCP/SR/RR 快照与队列溢出、max_missed/超时/CDR 字段、pair 并发切换（V2-07）。 |
| F-12 文档一致/契约冻结 | **部分关闭** | v2 已收敛默认 deny、首期边界、单写者、无跨 lane、事件队列等。仍有：§2.1 普通 bridge 与 proxy_media 参考语义措辞含混；§3.2 非法包“可选控制事件”与 §5.1 “或按 oracle 一致化”未决；§5.1 成功发送才推进 seq 与 legacy proxy 行为冲突；§5.3 RR “或排除”未决；§5.4 邮箱满与“不得丢关键命令”实现规则未落（V2-01/V2-03/V2-08）。 |

### 第二轮新增/剩余 findings

#### V2-01 [High] proxy_media 参考语义与普通 bridge/legacy 行为不一致，oracle 参照物与发送失败/非法包语义冲突

- **证据**：`redesign.md` §2.1（“现有 proxy_media 同 codec relay 参考语义可覆盖（不启用 jitter buffer/PLC）；非 proxy_media 普通 bridge 若需要 jitter/decode/frame 重定时，首期走 legacy”）、§3.2 step 3-5、§5.1（“输出固定 SSRC/独立 seq 仅成功 sendto 推进/发送失败不消耗 seq，与 legacy 发送失败回滚一致”“非法 CC/X/P 非零丢弃”“marker 按参考模型映射”）；`src/switch_rtp.c:10057-10119`（proxy_media legacy 分支：直接 `send_msg = frame->packet`，只改 `ssrc` 与 `++rtp_session->seq`，随后 send；不重算 marker/ts，不更新 `last_write_ts`，send 失败直接 `return -1*status`，**不**回滚 seq，且不校验/不跳过 PT 内容）；`src/switch_rtp.c:9490-9575,9621,9788-9790,9900-9920`（普通 `rtp_common_write`：marker 由 ts 跳变/10×ptime/CN/need_mark 重算并可 `ts=0`、可换 SSRC，send 失败 `seq -= delta`）；`src/switch_core_media.c:8666-8668`（默认 `RAW_WRITE`；普通 bridge 在无 jitter/decode 时也可能走 `SFF_RAW_RTP` 的 `rtp_common_write` 路径）；`src/switch_rtp.c:9025-9055`（proxy 分支在短包/version/PT 校验、`handle_rfc2833` 之前 `goto end` 返回 `SFF_PROXY_PACKET`，legacy proxy 可能转发 CC/X/P、非法长度/版本的包，而 v2 要求丢弃）。
- **触发与影响**：若首期 fast relay 覆盖普通 bridge（按 §2.1 措辞，普通 bridge 无 jitter/decode 时似乎可进快路径），但 oracle 以 proxy_media 行为为参考：marker 重算/重置、时间戳、发送失败 seq、统计/RTCP 差异会让 fast 与 legacy 普通 bridge 不一致；反之若以普通 bridge 为 oracle，发送失败 seq 与 v2 §5.1 对 proxy 的“成功才推进”又矛盾。畸形/CC/X/P 包 v2 丢弃而 legacy proxy 转发（且 proxy 跳过 payload-map 校验和 DTMF 解析），会使“逐包等价”oracle 无法同时满足两套参考。另 proxy 分支不更新 `last_write_ts`，但 RTCP SR 的 `sr->ts` 仍取 `last_write_ts`（`switch_rtp.c:1938-1955`），若参考 proxy 行为且启用 RTCP，SR 字段会另有差异。
- **建议**：在设计里明确二选一并冻结：(a) **首期 fast relay 仅覆盖 `CF_PROXY_MEDIA` 风格通道**（或显式模拟其精确行为），oracle 只对照 proxy_media legacy；或 (b) 覆盖普通 bridge 时，oracle 对照普通 bridge 的 `rtp_common_write` 语义，并把 marker/ts/SSRC 规则按该路径写成逐字段表。明确 send 失败是否回滚 seq（普通 bridge 回滚；proxy 不回滚），并明确非法 CC/X/P/短包/未知 version/PT 是丢弃还是按 legacy proxy 透传，且与 §3.2、§5.1、§10 统一；补充普通 bridge 与 proxy_media 两条路径各自的 oracle 用例（含 sendto 注入 EAGAIN/ENOBUFS、marker 跳变、CC/X/P、畸形包、RTCP SR 字段）。

#### V2-02 [High] 默认配置下 eligibility 几乎全拒且 AUTOADJ 判定时机未定义，首期可用范围被低估/不清晰

- **证据**：`redesign.md` §2.1（“无 ... AUTOADJ”“无 DTMF/CN 动态处理需求：`recv_te/te`（RFC2833 协商）...走 legacy”）、§3.1（建桥时接入同一 lane）；`src/switch_core_media.c:8650-8653`（除非 `disable_rtp_auto_adjust`/`SCMF_DISABLE_RTP_AUTOADJ`/AVPF，否则默认 `flags[SWITCH_RTP_FLAG_AUTOADJ]++`）；`src/switch_rtp.c:8877-8965`（AUTOADJ 在收到首个匹配源包并确认后才清除）；`src/switch_core_media.c:5881-5923`（通常 SDP 协商 telephone-event，设置 `te/recv_te > 0`；无 2833 时若 liberal DTMF 还会自动补 telephone-event）；`src/switch_rtp.c:5405-5425`（`set_telephony_event/cng_pt` 设置 RTP 状态）。
- **触发与影响**：建桥时通常早于首包（early media/answer），此时 AUTOADJ 标志仍为真；按 §2.1 字面任何 AUTOADJ 都拒绝，会导致默认配置下大量呼叫永远进不了 FAST_RELAY（或相反，若实现忽略该标志又破坏源地址固定语义）。同时常见 SIP offer/answer 协商 `telephone-event`，`te/recv_te > 95`，首期也会全量 fallback；若 benchmark 的 SDP/配置未明确关闭 AUTOADJ、telephone-event、CN、jitter buffer、`rtp_bugs`，路径证明会被拒绝或测出“new-dataplane == legacy”，无法验证 10x 目标。另外 `cng_pt` 仅在对端提供 CN 时设置，`AUTO_CNG` 随 `cng_pt` 开启；`te` 的默认/协商路径需列入负向矩阵。
- **建议**：在 eligibility 契约中精确定义 AUTOADJ 条件：首期建议 (1) 若 `SWITCH_RTP_FLAG_AUTOADJ` 仍置位则**在首包/源确认后**才允许进入，或直接要求 `disable_rtp_auto_adjust`/`SCMF_DISABLE_RTP_AUTOADJ` 并在 route_add 前校验；把这条写成 predicate 与测试（首包前/首包后/默认配置/显式关闭）。在 §9 harness 配置和 §10 oracle 中显式声明基准呼叫的 SDP（不含 telephone-event/CN）、关闭 AUTOADJ/jitter/媒体 bug，并增加“典型带电话事件/默认 AUTOADJ 的呼叫不得进入 FAST_RELAY”的负向断言；否则首期范围和性能结论会失真。

#### V2-03 [High] RTCP socket/字段所有权、RR 归属抉择与快照算法 schema 仍不完整

- **证据**：`redesign.md` §4（共享 `switch_rtp_t` 字段 ownership 表仅列 `sock_input/sock_output`、seq/ts/ssrc、`last_rtp_hdr`、统计、DTMF/CN；未列 `rtcp_sock_input/rtcp_sock_output`、`rtcp_from_addr`、`stats.rtcp`、`rtcp_frame`、`rtcp_last_sent/rtcp_interval` 等）、§5.3（“RR 的 fraction/cumulative lost/jitter 由 lane ... 维护（或首期若难以等价则把需要 RR 统计的流排除在快路径外）”；SR/RR 由会话固定定时器，lane 版本化快照）；`src/switch_rtp.c:2095-2166`（`rtcp_stats` 用 `timer.samplecount` 与原始 seq/SSRC 计算间隔抖动/扩展 seq/总丢包）、`src/switch_rtp.c:1938-2040`（SR 的 `ts = last_write_ts`、`pc/oc` 取 `stats.outbound` 与 payload 计数）、`src/switch_rtp.c:2823-3095`（RTCP SR/RR/SDES/FB 发送与 `rtcp_interval`/`rtcp_sent_packets`）、`src/switch_rtp.c:7840-8165`（会话处理 SR/RR、更新 `stats.rtcp.peer_ssrc/rtcp_frame`、`switch_rtp_reset_media_timer`）、`src/switch_rtp.c:2560-2585`（pump 对 rtcp fd 的 attach 逻辑）。
- **触发与影响**：v2 要求 lane 转发 RTCP 接收，却未把 RTCP socket 纳入 fd/所有者状态机；lane 不 poll RTCP fd 则 RTCP 不会到达会话；若 session 继续 poll/read RTCP 而 lane 也 poll 会抢包；若 session 在 lane 持有非阻塞 fd 期间写 RTCP（`rtcp_sock_output` 可能别名输入 fd）与 lane poll 同 fd 的并发语义/模式未定义。RR 统计“lane 维护或排除”仍是未决分支：若选择排除，所有开启 RTCP 的呼叫可能无法进入快路径（RTCP 为默认常见配置）；若选择 lane 维护，必须冻结算法（raw seq/SSRC 对原始入向流、到达单调时钟 vs legacy `timer.samplecount`）与快照字段。SR 的 SSRC 必须与 lane 输出 SSRC 相同，`sr->ts` 必须来自实际最后一个成功发送包的 RTP timestamp，`oc` 只能计 payload 字节且排除发送失败；v2 只写“提供计数/字节/ts/SSRC”，没有字段定义/版本一致性与读取时机。
- **建议**：把 RTCP 相关全部字段（`rtcp_sock_input/output`、`rtcp_from_addr`、`rtcp_interval`、`stats.rtcp`、`rtcp_frame`、`rtcp_last_sent` 等）加入 §4 ownership 表，明确 lane 是否 poll/归属 RTCP fd、session 发送 RTCP 与 lane 的并发/非阻塞模式、fd 别名与关闭/generation 规则；从“RR 由 lane 或排除”二选一冻结（给出完整 `stats.rtcp` 计算算法、时钟与快照 schema，或明确首期所有 `ENABLE_RTCP` 通道一律 legacy）；定义 SR 快照字段（成功发送的 `ssrc/seq/ts/packet_count/octet_count`、最后发送 timestamp、有效 payload 口径）与读取顺序，补 RTCP 独立 fd、SR/RR 字段一致性、RTCP 突发/溢出/拦截回退和 RTCP-only 超时用例。

#### V2-04 [High] 超时/丢包/挂机原因/统计算法仍未冻结到可实现

- **证据**：`redesign.md` §5.3（`last_activity` 定义事件集与 legacy 对齐“有效 RTP/RTCP 等；首期仅 eligible 流量”；固定周期“如 20ms/100ms，按 legacy 语义”检查超时、`max_missed_packets`；挂机原因“定义完整挂机原因映射”）、§5.1（route_remove 快照）；`src/switch_rtp.c:8364-8382`（`check_timeout` 判 `last_media` 超 `media_timeout`，执行 `execute_on_media_timeout` 并 `SWITCH_CAUSE_MEDIA_TIMEOUT`）、`src/switch_rtp.c:6971`（`read_rtp_packet` 中任意非零接收字节且配置 media_timeout/ICE 即更新 `last_media`）、`src/switch_rtp.c:8805`（成功读 RTCP 调 `switch_rtp_reset_media_timer`，该函数同时重置 `missed_count` 与 `last_media`，见 `switch_rtp.c:3653-3658`）、`src/switch_rtp.c:1798-1925`（`check_jitter` 的 flaws/burstrate/lossrate/MOS/error_log 依赖逐包到达时刻与 seq）、`src/switch_rtp.c:2095-2166`（`rtcp_stats` 依赖 `timer.samplecount`）、`src/switch_rtp.c:8683-8768`（`missed_count` 在 poll/timer 无包路径累计、`ret=-2`）、`src/switch_core_media.c:2855-2882`（read_frame 超时/`execute_on_media_timeout`/hangup）。
- **触发与影响**：快路径会话线程不读 RTP，legacy 的 `max_missed_packets`/`missed_count` 是按读循环 poll 周期而非按 seq 间隙累计的；若不定义等价算法，可能在 timer 模式下误判超时或在静音/单向流/仅 RTCP 流下永不超时。`last_activity` 事件集（合法 RTP、收 RTCP、被丢弃的畸形包/源伪造包是否算）决定单向静默和攻击注入下挂机时机；`execute_on_media_timeout`、`-2` 与 poll/socket/SRTP 错误挂机原因映射若不列表实现会挂错原因；`check_jitter`/`do_mos`/`stats.rtcp` 的输出字段和 `switch_rtp_get_stats`/CDR 在一致快照下如何计算未给 schema，“无并发写”无法替代算法定义。超时检查周期 20ms/100ms 仍是例子而非冻结值。
- **建议**：冻结 `last_activity` 精确事件集（明确合法 RTP、每包/RTCP、丢弃包、源不匹配包、CN/DTMF 排除），以及每方向独立还是共享；定义 `max_missed_packets`/`media_timeout` 在快路径的等价判据（按 wall-clock 静默、预期包数、RTCP 重置、hold 排除等）和超时检查固定周期/最大延迟，并给出与 legacy ticking/no-tick/5s poll 的 oracle 对照；把 `MEDIA_TIMEOUT`、`-2`、`execute_on_media_timeout`、poll/socket error、SRTP error 的完整挂机原因表写入设计；列出快照 schema（所需 inbound/outbound/rtcp/flaws/MOS/burst 字段与算法、CDR 读取点）。

#### V2-05 [Medium-High] quiesce 在途包策略、pair 事务并发、socket 模式/别名与状态回交细节未定

- **证据**：`redesign.md` §3.3（“排空/按策略处理在途包与 TX”“flood 下不得无限排空：定义 quiesce 超时/强制丢弃策略（计数、marker 或明确接受 seq 间隙）”“pair 原子切换”）、§4（所有权状态机、`sock_input/sock_output`）、§5.1（快照发布最后成功发送 seq/ts/ssrc、统计，session 继承）；`src/switch_rtp.c:2541-2600`（现有 pump attach 缓存 fd；`switch_rtp_reinvite.c` 地址族变化替换/别名 `sock_output` 并 detach）、`src/switch_rtp.c:2305-2465`（pump 挂起包/detach 丢弃语义）、`src/switch_rtp.c:3753-3800`（`switch_rtp_set_remote_address`）、`src/switch_rtp.c:2580-2582` 附近（现有 pump 用 `MSG_DONTWAIT` 保持 socket 原阻塞模式）。
- **触发与影响**：route_remove 时在途包“计数/marker/接受 seq 间隙”仍是多选，未冻结会导致不同场景丢包/重复/标记不同；flood 下若强制丢弃发生在 session 继承 seq 之前/之后，远端看到 seq 间隙与 marker/ts 语义不同。pair 原子切换由两个 session 线程同时触发（同时 hangup/transfer/re-INVITE/两个会话同时发起 route_add）时，谁拥有事务锁、失败回滚顺序、会话线程是否可能互等未定义，存在死锁或半 fast 状态风险。socket 在 lane 期间设非阻塞，切回 legacy 若未恢复原模式会改变 legacy recv/send 行为；`sock_input == sock_output` 别名 fd 与混合 IPv4/IPv6 pair 的 fd 表/发送地址族长度未定义；快照回交只写“seq/ts/ssrc/统计”，遗漏 `last_write_ts`、`send_msg` 状态、marker 重置状态等 legacy 写路径依赖字段。
- **建议**：冻结 quiesce 在途包策略（建议：停止新 RX 派发后把已收未转发包按顺序交付 legacy 或明确丢弃并记录，定义 marker/seq 处理与 RTCP 统计口径），并固定 quiesce 超时/强制策略而非“或”；定义 pair 事务唯一协调者/锁序/并发用例（双端同时 re-INVITE/hangup/transfer/route_add/remove），写清回滚；定义 `O_NONBLOCK` 与 socket 选项的保存/恢复、`sock_input/sock_output` 别名 fd、混合地址族 pair、RTCP fd 的注册/关闭规则；在快照中列出 legacy 写路径全部需继承字段和验证方式。

#### V2-06 [Medium] Eligibility 细则、bridge 等待模式等价清单与负向覆盖仍有缺口

- **证据**：`redesign.md` §2.1（列举排除项）、§3.3（“保留原 bridge 的 answer timeout、private event、消息解析、hangup/cause、bridge end、CDR、统计更新等逻辑，由定时器/控制事件驱动；定义等价清单并逐项测试”）、§5.2/§5.3；`src/switch_ivr_bridge.c:513-566,611-706,748-830,914-940`（transcoding/passthru、`read_frame_count`/`DEFAULT_LEAD_FRAMES`/`CF_MEDIA_ACK`、private event/UNBRIDGE 消息、`answer_timeout`、DTMF 队列+`input_callback`/`bridge_filter_dtmf`、channel events、`bridge_pre_execute_app`/exec/transfer、`CF_BRIDGE_NOWRITE`/`CF_HOLD`/`CF_LEG_HOLDING`/`CF_ACCEPT_CNG`、comfort noise）；`src/switch_core_io.c:100-110,166,235-360`（`CF_AUDIO_PAUSE_READ`/`CF_HOLD`/media bug）；`src/switch_core_media.c:12777-12800`（HOLD/UNHOLD）、`src/switch_core_media.c:5881-5923`（DTMF 2833/电话事件协商）。
- **触发与影响**：eligibility 名单仍未覆盖上述 bridge/通道入口（尤其 `bridge_filter_dtmf`、`input_callback`、`bridge_pre_execute_app`、`bridge_generate_comfort_noise`、`CF_HOLD_ON_BRIDGE`/`CF_LEG_HOLDING`、`CF_AUDIO_PAUSE_READ/WRITE`、`bypass_media_after_bridge`、early media/pre-answer、`rtp_rewrite_timestamps`、`rtp_pass_codecs_on_reinvite`、`rtp_liberal_dtmf`/`dtmf_type`），若实现漏检会在 hold/暂停/回调应用场景错误转发媒体。桥接线程在 FAST_RELAY 下不再有每帧 read：`read_frame_count` 不增长会阻塞 `CF_MEDIA_ACK` 后的逻辑（`bridge_pre_execute_app`、媒体 ack、display、banner、bypass_media_after_bridge、`ans_a/ans_b` 更新等）；同时 legacy 每轮会检查 `switch_channel_test_flag(CF_TRANSFER/CF_BRIDGED)`、`switch_ivr_parse_all_messages`、事件队列、DTMF 队列、answer timeout、`CF_SUSPEND` 等；仅靠 timer/控制事件而缺少来自 channel 消息/事件/kill 的唤醒源列表，会出现延迟或漏处理。
- **建议**：把 eligibility 做成可实现字段谓词表（逐项列出通道 flags、variables、callback 参数、rtp 字段、smh mparams、配置）并逐项加负向测试；把 `audio_bridge_thread` FAST_RELAY 的等价清单落成明确事件/定时器清单（唤醒源、deadline、`read_frame_count`/lead frames/media ack 处理、answer timeout、private event/message/UNBRIDGE、DTMF/输入回调、event queue、CF_SUSPEND/HOLD/TRANSFER、bridge end/CDR），并补“带 `input_callback`/`bridge_filter_dtmf`/comfort noise/early media/`bridge_pre_execute_app` 等必须 legacy”的测试。

#### V2-07 [Medium] Oracle 仍需冻结比较 schema、proxy/normal 双参照及缺失的对抗场景

- **证据**：`redesign.md` §9.1-9.3、§10（归一化语义、对抗用例、negative eligibility、ASAN/UBSAN/TSAN/fuzz）；现有测试 `tests/unit/switch_rtp_pump.c`、`switch_rtp_reinvite.c`、`switch_rtp_ice.c`、`switch_rtp_rtcp_adjust.c`、`switch_rtp_pcap.c` 未覆盖新 fast relay 的逐包协议等价。
- **触发与影响**：§10 的“归一化语义比对”尚未定义每种字段的比较规则（SSRC 为固定但不可预期值、seq 起始/增量、ts 偏移/回绕/marker、PT 映射、统计 counter、RTCP 字段关系），实现前无法判定通过/失败；缺少：
  - proxy_media legacy 与普通 bridge legacy 两条路径分别与 fast 对照（V2-01），含 sendto EAGAIN/ENOBUFS 注入后的 seq/统计预期、CC/X/P/短包/畸形 version/未知 PT/长度不匹配的 legacy 差异；
  - 默认配置（AUTOADJ 开、telephone-event/CN 协商）call 必须拒绝 fast（V2-02），以及同一进程内混合 eligible/ineligible pair；
  - pair 并发：两 session 同时 route_add/route_remove、同时 hangup/transfer/re-INVITE、route 边界注入、混合 IPv4/IPv6 本地/远端 pair、sock_input/sock_output 别名 fd、fd 复用陈旧 poll 事件、quiesce flood 超时强制策略、socket O_NONBLOCK 恢复；
  - bridge 等待等价：消息/private event/UNBRIDGE、answer timeout、media ack/lead frames、DTMF/输入回调、hold/unhold、pause/mute/`CF_BRIDGE_NOWRITE`、early media；触发应用/事件后是否及时退出；
  - RTCP/统计：RTCP 独立 socket 收包与会话写同 fd、SR 字段在发送失败/丢包后的精确值、RR 在注入丢包/乱序下的 fraction/cum/lost/jitter 算法偏差、队列溢出触发降级而非静默、RTCP-only/单向流超时、`execute_on_media_timeout`、`max_missed_packets`、CDR/MOS 字段对照；
  - 阶段 2 DTMF/CN 与阶段 3 tap 的契约测试尚无（首期可暂缓，但需明确阶段门禁）。
- **建议**：给出可执行的归一化比较 schema（每字段规则/容差/失败判定）、双参考路径 oracle、默认配置负向矩阵与上述并发/RTCP/超时用例；在阶段 0/1 门禁中明确 oracle 必须先失败/可通过（negative control）；同时把阶段 2/3 的前置契约评审写入阶段门禁。

#### V2-08 [Low] v2 仍有局部措辞/未决选项，需收敛为唯一契约

- **证据**：`redesign.md` §3.2 step 3（非法包“可选控制事件”）vs §5.1（“或按 oracle 若 legacy 不同则一致化”）；§5.1（seq 成功才推进）vs legacy proxy 分支（V2-01）；§5.3（RR “或首期若难以等价则排除”）；§5.4（邮箱满“请求失败/降级，不得丢关键命令”缺少保留配额/无锁仲裁细节）；§2.1 普通 bridge/proxy_media 范围表述。
- **触发与影响**：这些“可选/或”会留给实现者相反选择，导致协议语义、测试预期和性能范围不一致，尤其影响 oracle 可证伪性。
- **建议**：在进入阶段 1 前把每处“可选/或”改为唯一决策并写入契约表；若确实需要配置开关，给出默认值与测试矩阵，不允许实现默认分歧。

### 第二轮更新 Verdict

**ACCEPT WITH CHANGES**

v2 相比 v1 在首期边界（默认 deny、DTMF/CN 排除、无跨 lane/迁移、recording legacy、单写者、所有权状态机、事件队列、oracle 骨架）上有实质改进，F-03/F-09/F-10 首期已关闭，F-04 基本关闭；但 F-01/F-02/F-05/F-06/F-07/F-08/F-11 仍为部分关闭，新增 V2-01..V2-07 是进入阶段 1 前必须解决的协议正确性与可验证性问题。未发现需要整体否决方向的问题，故判定可接受修改后进入阶段 1。

### 第二轮剩余首期必须修改项

1. **冻结参考路径与 RTP 映射表（V2-01）**：明确普通 bridge 与 proxy_media 谁是首期覆盖对象，并针对实际被替代的 legacy 路径冻结 SSRC/seq/ts/marker/PT 映射、发送失败 seq、畸形/CC/X/P/短包/未知 PT 行为；补两条 legacy 路径各自的逐字段 oracle。
2. **冻结 AUTOADJ/DTMF/CN 判定时机与基准配置（V2-02）**：定义 AUTOADJ 在首包前/源确认后/显式关闭的条件与测试；明确典型 telephone-event/CN SDP 的 negative eligibility，并在 benchmark 中固定 SDP/配置及路径证明。
3. **补齐 RTCP socket/字段所有权并二选一冻结 RR 归属与快照 schema（V2-03）**：覆盖 `rtcp_sock_*` 字段、poll/写并发、fired event、RTCP 关闭/别名 fd；冻结 lane 侧 RR 统计算法或“所有 RTCP 流首期 legacy”；定义 SR 字段与版本快照一致性。
4. **冻结超时/丢包/挂机/统计算法（V2-04）**：明确 `last_activity` 事件集、`max_missed_packets` 快路径等价算法、超时检查固定周期与最大延迟、完整 hangup cause 映射、快照 stats/MOS/CDR schema。
5. **冻结 quiesce/pair 事务与 socket 模式/状态回交（V2-05）**：唯一化在途包处理与强制丢弃/marker 策略、pair 并发事务锁序与回滚、`O_NONBLOCK` 保存恢复、fd 别名/混合地址族/RTCP fd 规则、legacy 状态快照全字段。
6. **补 eligibility 与 bridge 等待等价清单（V2-06）**：将所有 bridge flags/vars/callback/early media/运行时 API 纳入谓词表；把 `audio_bridge_thread` FAST_RELAY 的唤醒源、lead frames/media ack、消息/事件/DTMF/hold/timeout/bridge end/CDR 等价清单落表并测试。
7. **补强 oracle 与对抗矩阵门禁（V2-07/V2-08）**：增加可执行归一化 schema、sendto 失败/畸形包预期、pair 并发、RTCP-only/队列溢出、mixed IPv4/IPv6、bridge wait 事件、统计/CDR 字段等用例；将 v2 中所有“可选/或”收敛为唯一契约后才能进入阶段 1。

## 第三轮聚焦复审（v3）

复核对象：`docs/review/media-dataplane/redesign-v3.md`、`docs/review/media-dataplane/stage0-report.md`、`stage0-data/` 及 `tools/media-plane-bench/fs_stage0.c`、`net_floor.c`（只读，基线 `831329c032`）。本复核聚焦协议正确性与 Stage 0 数据解释。

### V2-01..V2-08 关闭状态

| 编号 | 状态 | 复核结论与残余 |
|---|---|---|
| V2-01 proxy_media 参考模型与 RTP 映射 | **关闭（主体）；残余细节见 V3-06** | v3 §1/§2 明确首期仅 `CF_PROXY_MEDIA`，普通 bridge 固定 legacy；唯一参考冻结为 proxy_media legacy 分支；表冻结 version/CC-X-P 丢弃、PT 固定/变化降级、固定帧长丢弃、SSRC 固定、seq 发送前自增且失败不回滚、ts/marker 原样保留、非阻塞 sendto 失败计 drop、逐包源地址校验；畸形包差异明确声明为安全边界单列 oracle。残余：payload 长度不匹配只丢包不降级、输入 SSRC 变化策略未定义、非阻塞 sendto 失败与 legacy 阻塞 sendto 的差异需列为有意偏差并测试（V3-06）。 |
| V2-02 AUTOADJ/telephone-event/CN/DTMF 首期排除 | **关闭（需补重评估钩子/配置证据）** | v3 §1/§3 明确排除 `te/recv_te`、`cng_pt/AUTO_CNG`、带内 DTMF、注入/回调/`bridge_filter_dtmf`；AUTOADJ 要求显式关闭或首包源确认后清标志并重评估一次；answered+bridge/lead frames/media ack 后才进入；Stage 0 harness 实际设置 `disable_rtp_auto_adjust=true`，SDP 仅 `PCMU/8000` PT0，无 telephone-event/CN，满足首期准入前提（`tools/media-plane-bench/fs_stage0.c:315,324-338`）。残余：重评估触发点、默认生产配置下“等首包确认”会话桥接线程如何观察并进入 fast 的钩子未落；Stage0 report 应明确记录该配置。 |
| V2-03 RTCP socket/字段/快照/RR 归属 | **部分关闭** | v3 §4 补齐 `rtcp_sock_input/output`、`rtcp_from_addr`、`rtcp_frame`、`stats.rtcp` 等 ownership 表，定义 lane poll RTCP、独立高优先级队列/溢出降级、SR 用 `tx_ctl` 可靠命令、快照字段与 RR 字段。**但存在关键参考冲突**：proxy_media legacy 写分支不增加 `stats.rtcp.sent_pkt_count`、不更新 `last_write_ts`，且 proxy 模式无 timer（`timer_name=NULL`），`rtcp_stats` 的 `timer.samplecount` 不推进；v3 既要“唯一以 proxy_media legacy 为 oracle”，又要 lane 用单调到达时间维护 RR、会话按实际最后发送 ts/成功发送计数生成 SR，二者不能同时成立（V3-01）。此外 RTCP enabled 场景未在 Stage 0 测过，队列溢出触发降级与 RTCP 事件顺序/源校验未冻结。 |
| V2-04 超时/统计/挂机 schema | **部分关闭** | v3 §4 增加 `last_activity` 事件集、deadline scheduler 无每会话固定 tick、`max_missed_packets`/`media_timeout`、挂机原因列举、`do_mos`/CDR 一致快照。仍有：`last_activity` 声称按 legacy 对齐但明确不计非法/源伪造包，而 legacy `read_rtp_packet` 在源校验前（`switch_rtp.c:6971` 先于 `7024`）即更新 `last_media`，需声明有意差异并单列 oracle；`max_missed_packets` 在无逐包 read 下的等价算法未定义；“完整挂机原因映射”仍只列名称未给表；快照未列 `check_jitter`/`flaws`/`burst`/`lossrate`/`period_packet_count`/`error_log`/MOS 输入字段和算法（V3-04）。 |
| V2-05 handoff/quiesce/pair 并发/fd | **基本关闭（残余 V3-05）** | v3 §5 冻结唯一所有者状态机、A/主 leg 协调器、quiesce 固定超时强制丢弃/快照 ack、`MSG_DONTWAIT` 不改 socket 选项、`sock_input==sock_output` 别名、独立 RTCP fd、token+generation、MPSC 关键命令配额、事件队列降级、心跳监督；§2 列出快照回交字段。残余：pair 进入时双方 session 线程停止 legacy read 的双向握手/token 流程；quiesce 强制丢弃“可能产生 seq 间隙”的精确 seq 消耗规则；回交字段与 legacy `recv_msg/last_rtp_hdr`/stats 映射；`sendto(MSG_DONTWAIT)` 在 macOS 支持验证；RTCP fd 输入/输出别名与关闭顺序。 |
| V2-06 eligibility/bridge 等待等价清单 | **基本关闭** | v3 §3 显式列出 proxy/非 proxy、PT/ptime、hold/pause/mute/CF 标志、early media/app 回调/DTMF/CN/RTCP/ICE/SRTP/rtp_bugs/地址族/AUTOADJ 等；§6 列出 FAST_RELAY 唤醒源与等价清单（hangup/bridge end/CDR/answer timeout/lead frames/media ack/transfer/private event/channel event）。残余：需落成逐字段实现谓词表与逐项负向测试；`answer timeout/lead frames/media ack 已完成` 的具体进入 gate 与两线程同步未细化；`execute_on_media_timeout` 等排除项定义需与 `switch_core_media` 变量入口核对。 |
| V2-07 oracle/对抗矩阵 | **部分关闭** | v3 §8 要求阶段 1 补 sendto 失败/畸形包/负向 eligibility/并发路由 oracle；Stage 0 报告 §5 增加骨架并声明阶段 1 扩展。但可执行归一化 schema 仍抽象，Stage 0 oracle 只有基础不变式（常量 payload、`seq_gaps` 未纳入 `oracle.ok` 门禁、PT 硬编码 0），且未覆盖 RTCP enabled proxy baseline、AUTOADJ/telephone-event/CN 负向、pair 并发/队列溢出/超时/CDR 字段（V3-03）。 |
| V2-08 文档未决措辞 | **基本关闭（残余 V3-01/V3-06）** | v3 已将大部分“可选/或”改为唯一决策（proxy-only、seq 预递增不回滚、畸形丢弃、独立 RTCP、无跨 lane、无每会话 tick）。残余：RTCP 参考模型与 SR/RR 行为冲突（V3-01）；payload len 持久不匹配是否降级、输入 SSRC、PT 异常触发降级阈值仍需唯一化（V3-06）。 |

### 聚焦残余 findings

#### V3-01 [High] RTCP SR/RR/统计的“唯一 proxy_media legacy oracle”与 v3 新 RTCP 规则冲突

- **证据**：`redesign-v3.md` §1（“参考模型唯一冻结为现有 proxy_media 路径的可观测行为”）、§4（RTCP 独立 socket、lane 维护 RR `extended_max_seq/cycles/base_seq/expected/recv/lost/fraction/jitter`，以单调到达时间；SR 用每次成功发送的 `last_sent_ts`/`packet_count`/`octet_count`；与 legacy `rtcp_stats` 逐字段对照，“首期以 proxy_media legacy 实际行为为准，不另行发明不同口径”）；`src/switch_rtp.c:10057-10124`（proxy_media 写分支仅改 SSRC/seq 后直接发送，只更新 outbound `raw_bytes/media_bytes/media_packet_count/packet_count`，**不**更新 `last_write_ts`，**不**增加 `stats.rtcp.sent_pkt_count`）；`src/switch_rtp.c:2854-2879`（`check_rtcp_and_ice` 用 `!stats.rtcp.sent_pkt_count` 判 RR，否则 SR 并将 `sent_pkt_count=0`），`src/switch_rtp.c:9935-9936`（唯一 `sent_pkt_count++` 在 `rtp_common_write`，proxy 分支不经过）；`src/switch_rtp.c:1938-1955`（`sr->ts = last_write_ts`）；`src/switch_core_media.c:8760-8780`（proxy 分支 `timer_name = NULL`，`timer_legs=0`），`src/switch_rtp.c:2095-2166`（`rtcp_stats` 用 `timer.samplecount` 算 `pkt_tsdiff`/interarrival jitter）。
- **触发与影响**：在已启用独立 RTCP 的 proxy_media 呼叫上，legacy proxy 写路径从不递增 `sent_pkt_count`、不更新 `last_write_ts`，且无 RTP timer，`true` legacy 实际会一直满足 RR 分支（永不发 SR）并以不推进的 `timer.samplecount` 计算 jitter；v3 的 fast path 则会按实际发送生成 SR 并用单调时钟计算 RR。两者 oracle 逐字段对照必然不一致。Stage 0 明确“无 RTCP”（`stage0-report.md:80`），当前没有任何 proxy_media RTCP 基线数据，无法据此冻结 fast RTCP 语义。此外 `rtcp_stats_init`/`stats.rtcp` 的 SSRC/base_seq 初始化在 fast 模式由 lane 维护，而 session 的 `process_rtcp_report`/`rtcp_generate_report_block` 还持有 `stats.rtcp.peer_ssrc`/`rtcp_frame` 等字段，需明确快照读写方向。
- **建议**：二选一清晰冻结：(a) 将 RTCP 明确声明为**有意协议修正/偏离 legacy proxy**（推荐：按 RTP/RTCP 标准用实际成功发送计数/ts 生成 SR、lane 按到达单调时钟计算 RR），oracle 改为对照 RFC 字段关系与 legacy normal bridge 或由协议独立校验，不再声称 proxy_media legacy 是 RTCP 唯一 oracle；或 (b) 严格复制 legacy proxy 的缺陷行为（不推荐，但必须写死并在 oracle 接受）。无论哪种，都必须在 Stage 0/1 增加 **RTCP enabled 的 proxy_media 真实基线**（独立 RTCP socket、手发/自动 SR/RR、含丢包/乱序）并冻结 `stats.rtcp`/`rtcp_frame` 字段方向、快照 schema、RTCP 源地址/SSRC 校验与溢出降级顺序。

#### V3-02 [High] Stage 0 验收口径与首期范围不匹配：proxy-only fast path 不能以 normal ticking 作为同口径 10x 基线

- **证据**：`redesign-v3.md` §1（首期 fast relay **只覆盖 `CF_PROXY_MEDIA`**；普通 non-proxy bridge 固定 legacy，不进入首期 FAST_RELAY）、§7（引用 Stage 0：normal ticking 74.8 µs/rx-pkt、proxy_media 55.3 µs/rx-pkt；本机 10x 相对 ticking 目标 7.48 µs，relative notimer/proxy 5.75/5.53 低于 6.45 物理下界；建议 macOS 主验收以 normal ticking 为基线 ≥10x）；`stage0-report.md:8-31,107-109,122-144`（Stage 0 明确 proxy 模式 `timer_legs=0`，normal ticking 有 4.5 idle cores 的定时器开销；报告建议主验收 normal ticking）；`tools/media-plane-bench/fs_stage0.c` 的 `--mode proxy|normal` 是不同会话媒体路径与 timer 配置；Stage 0 报告第 80 行明确“无 RTCP”。
- **触发与影响**：
  - 首期 `new-dataplane` 仅对 CF_PROXY_MEDIA 生效；用 normal ticking 作 10x 基线比较的是**另一个 legacy 模式**（且 ticking 的计时器/静音/时间戳行为与 proxy 不同，见 V3-03）。这样的比值混合了“去掉 ticking 开销”和“事件循环 relay 加速”，且 normal bridge 生产流量在阶段 1 根本无法进入 FAST_RELAY，性能结论不能外推到默认 normal 流量；如果 benchmark 运行 normal 模式并启用新数据面，path proof 应显示没有 FAST_RELAY leg，从而无法测出收益。
  - 若与同路径 proxy_media legacy（55.29 µs）比较，Stage 0 自己的 floor 6.45 µs 推出 10x 目标 5.53 µs 低于 floor（最大约 8.6–8.9×），所以首期 proxy-only 无法在 macOS 1000 legs 达成 10x（报告已诚实说明，需 Owner 决策）；v3 不能同时保留“proxy-only 首期”和“相对 normal ticking 达成 10x”作为阶段 1 验收而不明确这是跨模式/后续阶段目标。
  - Stage 0 基线不含 RTCP/超时/快照/队列开销；v3 阶段 1 却要求独立 RTCP fd poll、SR/RR 生成 tx_ctl、seqlock 快照、deadline 调度。若基准仍跑“无 RTCP”而实现包含 RTCP 支持（即使配置未启用 RTCP 开销可能低），必须明确基准配置与生产配置一致，且在 legacy 与 new 两侧同时启用/禁用同一组功能后比较。
- **建议**：在设计中把“验收基线模式”与“首期 eligible 范围”对齐：阶段 1 的主对比应采用**同模式 proxy_media legacy（含相同 RTCP/timeout 配置）**，并接受/上报其物理 floor 上界（≤约 8.6–8.9x on M4 1000 legs）除非 Owner 明确将 normal ticking 作为跨阶段业务目标并标注 non-like-for-like；或在阶段 2 扩展普通 bridge 后再以 normal ticking 作为主基线。基准报告同时列 legacy/new 两侧的 eligibility、RTCP/DTMF/CN/AUTOADJ 配置和路径证明；不要把还没进入 FAST_RELAY 的 normal ticking 流量计入 fast 加速比。另需把 `cpu_us/rx-pkt` 的分母口径固定为同一方向/同一事件计数（Stage 0 已定义 peer received forwarded packet，继续沿用）。

#### V3-03 [High] Stage 0 oracle/数据解释存在未解释异常与门禁缺口，不能作为协议正确性冻结依据

- **证据**：`stage0-report.md:146-168`（oracle 骨架字段、normal ticking `ts_jumps` 16–181、notimer/proxy 0，称“ticking 路径存在真实的时间戳/静音时序差异”）；`docs/review/media-dataplane/stage0-data/*.json`（normal ticking `rtp_stats_in_packets` 150205 而 `out_packets`/`peer rx_packets` 149185，差值 1020；notick/proxy in==out；`ts_jumps` 181）；`tools/media-plane-bench/fs_stage0.c:467-499`（`payload_mismatch` 仅检查每 leg 常量字节 `0x40+((i^1)&0x3f)`，不校验逐包唯一 payload/顺序；`ts_jumps` 假设固定 `samples` 步进）、`tools/media-plane-bench/fs_stage0.c:939-940`（`oracle.ok` 只门禁 `bad_ver/bad_pt/bad_len/ssrc_changes/payload_mismatch`，**未包含 `seq_gaps`、`ts_jumps`**）；`tools/media-plane-bench/fs_stage0.c:467` 的 `bad_pt` 检查硬编码 `(rbuf[1] & 0x7f) != 0`（仅 PCMU PT0）；`stage0-data/env.txt`（运行窗口 loadavg 17.50，10 核），500-call 仅单次。
- **触发与影响**：
  - normal ticking 的 `stats_in > stats_out` 与 `ts_jumps` 同现，说明 ticking 路径可能真的丢弃/flush 了部分输入包（例如 `do_flush`/timer/返 CNG 路径，`switch_rtp.c:6523` 会 `flush_packet_count++/packet_count++`；或 read/write 状态路径），而不是单纯“时间戳/静音时序差异”。报告未做逐包 trace 或原因归因，就把该差异建议“按 legacy 基准冻结”，可能把丢包/静默行为当成合法 oracle；同时 Stage 0 用它作为主基线，`ts_jumps` 异常未解释会影响基线可信度。对阶段 1 proxy-only，真正相关的是 proxy_media 基线（其 `ts_jumps=0`），但仍需解释 normal ticking 数据以免后续阶段 2 误用。
  - oracle 的 `payload_mismatch` 用常量 payload 无法检测 payload 字节被改写、重复、错序、截断以外的情况（每个包 payload 相同，重数组包的 payload 仍匹配）；`seq_gaps` 不在 `oracle.ok` 门禁中，若出现 gap 报告仍可能显示 `oracle.ok=true`；`bad_pt` 硬编码 PT0，不支持 PCMU/PCMA 合规白名单和 PT 映射；无 `marker`/ts 连续性（proxy 模式）或 sendto 失败/畸形包/负向 eligibility 字段；500-call 单次且负载高，7.48 µs 的紧阈值敏感性未量化。
  - Stage 0 `floor` 是单线程 loopback `recv()+sendto()`（`net_floor.c`，sender 100k 目标 receiver 约 80k，3 次），不含 RTP 解析/改写/路由/RTCP，将其称为“物理下界”可解释为特定测量配置的经验下限；多线程/内核调度可能更差，但也不能排除 Linux 批量 syscall 降低；作为 Owner 决策依据可以，结论应标明“本机该 syscall 序列单线程实测 floor”，而非普适物理常数。
- **建议**：阶段 1 前完成：① 对 normal ticking 的 `stats_in/out` 差值与 `ts_jumps` 做逐包 trace 归因（明确是 CNG/flush/丢包/时间戳重写），不要把未解释差异当作“合法 legacy 基线”；② 将 `seq_gaps`、允许的 `ts_jumps`、`marker`、PT/PCMA、RTCP 字段纳入 Stage 1 oracle 显式门禁，修正 `bad_pt` 白名单参数化；③ 使用逐包唯一 payload/序号模式（至少 payload 含可验证序列/散列）验证字节保序、重复、丢包、payload 改写；④ 500-call 增加重复/安静机器或给置信区间；明确 floor 为测量配置的经验下界；⑤ 增加 proxy_media + RTCP enabled、sendto 失败、畸形包、negative eligibility（带 telephone-event/CN、AUTOADJ 未清）等 oracle 用例，并报告 `oracle.ok` 的完整失败条件。

#### V3-04 [High] 超时/丢包/hangup/统计 schema 仍未完全落地，且 `last_activity` 与 legacy 规则存在未声明的差异

- **证据**：`redesign-v3.md` §4（“`last_activity` 事件集... 按 legacy `switch_rtp_reset_media_timer`/`last_media` 规则对齐；非法/源伪造丢弃包不计入... 定义并测试最大检查延迟；完整挂机原因映射：`MEDIA_TIMEOUT`、`max_missed_packets -2`、socket error、SRTP error 等与 legacy 对齐... 统计快照 schema：inbound/outbound 基础计数、字节、丢包、错包、rtcp 字段、last_rx/last_tx 单调纳秒；`switch_rtp_get_stats()`/`do_mos`/CDR 在会话一致快照上计算”）；`src/switch_rtp.c:6968-6972`（`last_media` 在 `if (*bytes)` 后立即更新，早于 `7024` 的源地址检查/`7145` 的 payload 校验），`src/switch_rtp.c:3653-3658`（`switch_rtp_reset_media_timer` 同时清 `missed_count` 与 `last_media`），`src/switch_rtp.c:8805`（RTCP 成功读重置）；`src/switch_rtp.c:1798-1925,1714-1758,2095-2166`（check_jitter/do_mos/rtcp_stats 所需字段与算法）；`src/switch_rtp.c:8689-8768`（`max_missed_packets`/`missed_count` 按 read loop poll/timer 计数）；`src/switch_rtp.c:10230-10255`（`switch_rtp_get_stats` 内 `do_mos` 修改共享 stats）。
- **触发与影响**：v3 说按 legacy 对齐，但明确让非法/源伪造包不计入 `last_activity`；legacy 对任意非零收到的字节（包括未知 PT/畸形包、甚至源地址校验之前）更新 `last_media`，因此攻击/畸形流量下超时行为不同，必须标为有意差异并分别 oracle（否则会掩盖挂机时机变化）。`max_missed_packets` 的原语义是读循环无包次数，不是 seq loss/静音时长；无每包 read 的 fast path 若仅用 deadline 不知如何计算等价 `-2`/挂机。v3 仍未给完整挂机原因映射表、`max_missed` 公式、超时检查最大延迟与 `execute_on_media_timeout` 行为（该变量在 eligibility 排除，但需明确排除路径）；快照 schema 未列 `recved/flaws/bad_stream/loss/burstrate/lossrate/mean_interval/variance/period_packet_count/error_log` 及 MOS 计算/写回归属。`do_mos` 在 legacy 的 `get_stats` 中会修改 shared stats，而 v3 同时禁止并发写 shared stats，需说明 fast 模式下只在 session 本地副本算还是如何发布。
- **建议**：冻结并写出 `last_activity` 事件表及与 legacy 的**有意差异声明**（合法 RTP/CN 排除/RTCP/RTCP 重置/非法或伪造不计），相应调整 timeout oracle；定义 fast 下 `max_missed_packets` 等价判据/公式（或首期禁用 `max_missed_packets`/`media_timeout` 通道走 legacy 并明说）；输出完整 hangup cause 映射表及触发 deadline/最大延迟；补全 stats 快照字段、`check_jitter`/`burst`/MOS/CDR 算法、读/写归属与快照一致性测试。

#### V3-05 [Medium] Handoff/quiesce/pair 双向握手与状态回交细节仍未完全冻结

- **证据**：`redesign-v3.md` §5（pair 事务由 A/主 leg 协调器发起；`pair_add` 后 lane 注册双方 leg；`pair_quiesce/remove` 停止 RX/TX、发布快照、ack 超时强制丢弃计 `quiesce_drops`，在途被丢包可能产生 seq 间隙；`route_remove` 快照回交字段）、§6（FAST_RELAY 等待与进入条件）；`src/switch_ivr_bridge.c:356,979,1613`（两条 leg 各由自身 session/bridge 线程调用 `audio_bridge_thread`），`src/switch_ivr_bridge.c:558,611,775`（`read_frame_count`/`media_ack` 进入条件）；`src/switch_rtp.c:2580-2582`（现有 pump 用 `MSG_DONTWAIT` 保持 socket 模式）；`tests/unit/switch_rtp_reinvite.c`（地址族切换/pump detach 语义）。
- **触发与影响**：pair 切换需要 A、B 两个 session 线程同时停止 legacy read（包括 B 线程可能阻塞在 `read_frame`/唤醒接口），v3 只说 A 协调、lane ack 后双方进入，未明确 B 侧的暂停确认/token 顺序；若 A 发 `pair_add` 时 B 仍在 legacy read，会出现两读者抢包/漏包，若 B 在 quiesce 中仍发/读包可能出现半状态。quiesce 强制丢弃“可能产生 seq 间隙”与 §2“seq 只在发送前递增/丢弃不额外造 gap”规则未闭合：需明确丢弃是发生在 seq 预递增前还是后、`quiesce_drops` 是否造 gap、是否影响 RTCP SR `packet_count`。快照回交列表未包含 legacy 路径恢复所需的 `recv_msg/last_rtp_hdr`、RTCP 定时/统计、`last_write_ts` 与 sent_pkt_count 等具体映射；`sendto(MSG_DONTWAIT)` 平台可用性/阻塞 race 及 RTCP fd 独立别名规则需要实现前验证。
- **建议**：补双向进入/退出握手时序（B 暂停 legacy read → ack/token → A 发 pair_add；退出时双方停止新命令与 TX 排空顺序），增加双端同时 hangup/transfer/re-INVITE/route_add 竞争测试；冻结 quiesce 丢弃的 seq 消耗/间隙语义并与 oracle/统计一致；列出 legacy 恢复全部字段映射和验证用例；确认 Darwin/Linux `MSG_DONTWAIT` 在 sendto 的行为和回退方案。

#### V3-06 [Medium] RTP 运行时细节仍有未冻结语义：payload 长度不匹配不降级、输入 SSRC、PT 异常触发全 pair 降级

- **证据**：`redesign-v3.md` §2（payload len 必须等于固定帧长，否则丢弃计数；PT 变化/未知 PT → quiesce 降级；SSRC 输出固定、不随输入 SSRC 变化（记录/测试）；version/CC/X/P 丢弃计数）、§3（仅列部分 eligibility 变量；runtime 变化触发同步降级）；`src/switch_rtp.c:10057-10124`（legacy proxy 不检查 payload len/PT/SSRC，直接改 ssr/seq 转发）；`src/switch_rtp.c:9024-9045`（proxy 分支 early return，不执行后续长度/PT/CNG/DTMF 处理）。
- **触发与影响**：合法但帧长与当前协商 ptime 不同的 G.711 RTP（如对端未重协商却从 20ms 改发 10/30ms，或异常/恶意源污染）在 legacy proxy 会被原样转发，而 fast path 对所有包永久丢包且不上报降级——通话保持连接但单向无声，且不触发 legacy 恢复；若视为“畸形安全丢弃”应明确 oracle/产品语义，否则应对持续/单次长度不匹配触发 quiesce 降级并计数。输入 SSRC 变化（对端流重启/串流）未定义是忽略（继续按输出固定 SSRC 转发）还是降级；若忽略，ts 原样透传会造成输出流 ts 跳变，需 oracle 覆盖。任何未知 PT 或异常包立即触发整 pair quiesce→legacy，会给对端/网络一个包级 DoS 杠杆（单个异常 PT 包即打落 fast path，造成性能抖动和 legacy 路径压力），需明确阈值/是否只丢包计数（与 legacy proxy 透传比较）或至少限速与测试。
- **建议**：明确 payload len 不匹配的处理：建议计数并触发 pair 降级（或按阈值）而非永久静默丢包，或明确标注为安全拒绝并与 legacy proxy 差异单列 oracle；定义输入 SSRC 变化与 PT 异常触发降级的阈值/去抖；补充 G.711 10/20/30ms 帧长变化、未知 PT 泛洪、输入 SSRC 变化的 oracle 用例。

#### V3-07 [Low] Stage 0/验收结论表述应保留校准限定

- **证据**：`stage0-report.md:18-31,122-144`（将 `net_floor` 6.45 µs 称为“物理下界”，建议 macOS 主验收 normal ticking ≥10x）；`tools/media-plane-bench/net_floor.c`（单线程 loopback、sender 成功到达约 80%，不含 RTP 解析/改写/路由/RTCP）；`stage0-data/env.txt`（loadavg 17.5，500-call 单次）；`redesign-v3.md` §7（引用为校准结果）。
- **触发与影响**：单线程 floor 的测量范围与生产多 lane/多 leg 负载不同，且 500-call 单次高负载运行存在噪声；将其表述为普适物理下界或在未确认 Owner 前写入阶段门禁，可能造成不可达阈值争议或掩盖其它配置成本。
- **建议**：保留“本机该 harness/syscall 序列的实测经验下界（单线程、loopback、无解析/改写）”，注明 500-call 单次与负载；Stage 1 阈值须等 Owner 确认并区分同模式/跨模式验收，Linux 重测前不冻结。

### 第三轮聚焦复审更新 Verdict

**ACCEPT WITH CHANGES**

v3 已关闭 V2-01（主体）、V2-02、V2-05/V2-06（基本）、V2-08（基本），并显著强化了唯一 proxy_media 参考、单写者、RTCP ownership/队列、handoff 所有权与 Stage 0 harness；但 V3-01（RTCP 与唯一 proxy_media legacy oracle 的语义冲突）、V3-02（验收基线模式与 proxy-only 首期范围错配）、V3-03（Stage 0 oracle 门禁缺口与 ticking 数据未归因）、V3-04（超时/统计/hangup schema 与 last_activity 差异）仍是进入阶段 1 前必须关闭的高优先级问题，另有 V3-05/V3-06/V3-07 需补契约/测试/表述。

### 第三轮进入阶段 1 前必须修改项

1. **解决 RTCP 参考模型冲突（V3-01）**：明确 RTCP 是“有意协议修正/偏离 legacy proxy”还是严格复制 proxy 行为；若修正，需提供 RTCP enabled 的 proxy/legacy 对照基线与字段 oracle（SR ts/pc/oc/ssrc、RR fraction/cum/lost/jitter、stats.rtcp/rtcp_frame 方向、RTCP 队列溢出降级顺序）。不要同时声称唯一 proxy_media oracle 与新的 SR/RR 语义。
2. **对齐首期范围与验收口径（V3-02）**：阶段 1 主对比必须为同模式 proxy_media legacy（可另报 normal ticking 作为跨阶段/业务参考），明确 proxy 同模式 10x 受 floor 限制需 Owner 决策；基准与 legacy/new 两侧同时固定 RTCP/timeout/eligibility 配置，并纳入 RTCP/快照/控制开销或明确分项报告。
3. **补强 Stage 0 oracle 与数据归因（V3-03）**：解释并逐包归因 normal ticking `stats_in-out` 差值与 `ts_jumps`；把 `seq_gaps/ts_jumps/marker/PT 白名单` 纳入门禁，payload 改为逐包唯一可验证模式，增加重复/噪声说明；将 floor 表述限定为实测经验下界。
4. **冻结超时/统计/hangup schema 与 `last_activity` 差异（V3-04）**：输出完整 hangup cause 表、`max_missed_packets` 快路径等价算法/deadline 最大延迟、`check_jitter`/MOS/CDR/RTCP 快照完整字段与算法；声明非法/源伪造不计入 `last_activity` 相对 legacy 的有意差异并纳入 oracle。
5. **冻结 handoff 双向握手与 seq 丢弃语义（V3-05）**：明确 A/B 两线程停止 legacy read 的确认/token 顺序、quiesce 强制丢弃是否消耗 seq 及 gap/统计口径、legacy 恢复字段完整映射、`MSG_DONTWAIT` 平台行为与 RTCP fd 规则，补并发测试。
6. **冻结剩余 RTP 运行时规则（V3-06）**：明确 payload 长度不匹配是否降级（而非永久静默丢包）、输入 SSRC 变化策略、异常 PT 触发降级的阈值/去抖，并加入相应 oracle。
7. **补充阶段 1 oracle 门禁清单（结合 V2-07/V3-03）**：sendto EAGAIN/ENOBUFS、畸形/CC/X/P/未知 PT/长度不匹配、negative eligibility（telephone-event/CN/AUTOADJ 未清/普通 bridge）、pair 并发、RTCP enabled 基线、队列/池溢出、假时钟超时/CDR 字段逐项作为可执行失败条件。

## 第四轮聚焦复审（v4）

复核对象：`docs/review/media-dataplane/redesign-v4.md`（2026-12-15，基线 `831329c032`）。对照 `src/switch_rtp.c`、`src/switch_core_media.c`、`src/switch_ivr_bridge.c`、`src/switch_core_io.c`、`src/include/switch_types.h`、`src/include/switch_utils.h` 及阶段 0/1 门禁条款只读复核；未修改源码或设计文档。Owner 约束“10x 不放宽、不降档，生产档 2000/5000 calls 为阶段 1 目标”在 v4 §8.1/§9 已保留，本复审不建议任何降档口径。

### V3-01..V3-07 关闭状态总表

| 编号 | 状态 | 复核结论与残余 |
|---|---|---|
| V3-01 RTCP 参考模型冲突 | **部分关闭（残余 V4-03/V4-04/V4-06）** | v4 §1.1/§4.1 已明确“RTP 映射唯一 proxy legacy oracle；RTCP 为有意协议修正/偏离 legacy proxy 缺陷”，并给出 SR/RR 字段、队列/事件、所有权与源校验方向。但 RECV 事件语义写错（legacy 仅 SR/RR fresh 才触发、存在合并/陈旧字段），legacy 对 RTCP 源/version 不校验且 success 即重置 media timer 未声明为有意差异，SR/RR 判定计数与周期/首 4 包 cadence 未冻结。 |
| V3-02 基线模式与首期范围对齐 | **关闭** | §8.1 冻结阶段 1 主验收基线为同语义 `proxy_media legacy`、同 eligibility/RTCP/timeout 配置的 RTCP-off/on 矩阵，normal ticking 仅作阶段 2 参考；Owner 2000/5000 calls 10x 目标保留且不得改口径。协议侧无残余。 |
| V3-03 Stage 0 oracle/数据解释 | **关闭（契约层面）；阶段 1 实施门禁** | §8.3 将 `path_proof.ok && oracle.ok` 纳入退出码，`oracle.ok` 纳入 `seq_gaps/bad_frame_len/bad_ccxp/marker/seq_map/ts_map/ssrc_map/pt_map` 等，payload 改逐包唯一模式，PT 白名单参数化，normal ticking 差值留阶段 2 使用前 trace 归因；剩余为阶段 1 实现执行与差异 oracle 的 expected-divergence 表（归入 V4-08）。 |
| V3-04 超时/统计/挂机 schema | **部分关闭（残余 V4-01/V4-06/V4-07/V4-11）** | v4 给出 `last_activity` 有意安全差异、`max_missed_packets` 处理、deadline 调度、统计全字段/pure functions、挂机表；但 `media_timeout` 与 `max_missed_packets` eligibility 自相矛盾（V4-01），超时比较/快照时效/legacy 5s poll 差异未闭合（V4-07），计数公式与 `do_mos`/error_log 语义未冻结（V4-11），socket/lane fault 挂机原因仍以“原 cause/同 legacy 注入”代替具体映射（V4-07）。 |
| V3-05 handoff/quiesce/pair/fd | **部分关闭（残余 V4-05/V4-10）** | quiesce 强制丢弃不消耗 seq/不改成功统计已冻结，MSG_DONTWAIT 不改 socket 选项、RTCP fd 别名规则、token+generation、迟到 ack 回收已补。但进入 fast 时的 legacy 流状态（SSRC/seq/ts/stats/RTCP/jitter 内部状态）快照与回交字段映射不完整（V4-05），且 §6.1 step 2“未收到 FAST_ENTER 前不得回 legacy”与 step 4 `RESUME_LEGACY` 直接矛盾（V4-10）。 |
| V3-06 RTP 运行时规则 | **部分关闭（残余 V4-08）** | v4 §3 已给出 payload 长度不符立即 `PAYLOAD_LEN` 降级、输入 SSRC 变化不降级/输出 SSRC 固定/ts 原样、PT 意外 3 包/100ms 降级阈值。但这些规则相对 legacy proxy 透传行为属有意差异却未像 CC/X/P/sendto/last_activity 那样逐项声明并写入差分 oracle；PT 输出“保持协商值”与 legacy audio 原样保留输入 PT 不一致；lane 侧降级通知与批内剩余包/seq 语义未冻结。 |
| V3-07 Stage 0 表述校准 | **关闭** | §8.2 将现有 floor 限定为 raw single-socket reference / paced single-lane naive empirical floor，明确不是物理墙，并要求阶段 1 多 lane、真实 offered load 与批量/busy-poll/io_uring/AF_XDP 数据；无残余协议问题。 |

### 残余 Findings（V4-xx）

#### V4-01 [High] `media_timeout` 与 `max_missed_packets==0` eligibility 自相矛盾，§5.1/§5.2 的 fast 超时路径不可达

- **证据**：`redesign-v4.md:109-111`（§2 item 8 要求 `max_missed_packets == 0`，>0 走 legacy）、`:209-210`（§5.1 再次声明 >0 legacy）、`:237`（§5.2 表 `max_missed_packets >0` 不 eligible），但 `:211-228` 与 `:234-236` 又定义 fast 下 `media_timeout > 0` 的 deadline/last_activity/hangup 契约；`src/switch_core_media.c:2787-2793`（`check_media_timeout_params` 在 audio engine 设置 `media_timeout` 时同步计算 `engine->max_missed_packets = (samples_per_second * media_timeout / 1000) / samples_per_packet` 并调用 `switch_rtp_set_max_missed_packets`）；`src/switch_rtp.c:8689-8699,8752-8758`（legacy 同时存在时 `media_timeout` 优先 `check_timeout`，`max_missed` 的 `-2` 分支被跳过）。
- **触发与影响**：生产配置只要设置 `media_timeout`/`media_timeout_audio`，proxy_media audio 会话的 `max_missed_packets` 必然 >0，因此按 v4 §2 item 8 永远不 eligible；v4 §5.1/§5.2 精心冻结的 fast media_timeout 实现、假时钟 ±10ms oracle、`SWITCH_CAUSE_MEDIA_TIMEOUT` 最终都无法被任何真实配置触发。反之若实现为了触发 §5.1 而放宽 item 8，又会把显式 `rtp_timeout_sec`/真正 `max_missed_packets` 通道错误放入 fast，破坏 legacy `-2`/超时优先级语义。
- **具体修复建议**：二选一并写入唯一契约：(a) 最简：声明首期 fast 也不支持 `media_timeout > 0`（eligibility 增加 `media_timeout == 0` 且 `rtp_timeout_sec`/max_missed 为 0，二者都走 legacy），删除/后置 §5.1 fast timeout 契约；或 (b) 明确区分“显式 `max_missed_packets`/`rtp_timeout_sec`”与“由 `media_timeout` 推导的 `max_missed_packets`”，eligibility 检查 engine/rpt 的原始来源或显式配置标志，允许 `media_timeout` 通道进入 fast，并冻结 legacy 优先级（`media_timeout` 胜出、只按 `last_activity` 超时，不触发 max_missed `-2`），在负向/正向 eligibility 测试与超时 oracle 中同时覆盖 `media_timeout` only、`rtp_timeout_sec` only、两者并存三种配置。

#### V4-02 [High] `RTCP_AUTOADJ` 拒绝项使 AUTOADJ 初始等待路径永远无法进入 fast

- **证据**：`redesign-v4.md:86-87`（§2 item 3 拒绝 `RTCP_AUTOADJ`）、`:106-108`（§2 item 7）与 `:39-42`（§1.2）允许初始 `LEGACY_BRIDGE_AUTOADJ_WAIT`，要求 legacy 首包源确认清零 AUTOADJ 后重评估一次；`src/switch_core_media.c:8772-8775`（proxy_media 默认在非 disabled 时置 `SWITCH_RTP_FLAG_AUTOADJ`）；`src/switch_rtp.c:6131-6142`（`switch_rtp_set_flag(AUTOADJ)` 同时设置 `SWITCH_RTP_FLAG_RTCP_AUTOADJ=1`、threshold=1）；`src/switch_rtp.c:8935-8954,8960-8967`（RTP 源确认只 `clear_flag(AUTOADJ)`，没有清 `RTCP_AUTOADJ`）；`src/switch_rtp.c:8315-8351`（`RTCP_AUTOADJ` 只能在收到 RTCP 且地址匹配后清除；RTCP 关闭时永远不会清除）。
- **触发与影响**：默认（未设置 `disable_rtp_auto_adjust`/`SCMF_DISABLE_RTP_AUTOADJ`）的 proxy_media 呼叫在首包 RTP 源确认后，AUTOADJ 已清但 `RTCP_AUTOADJ` 仍为 1；若 RTCP 关闭则永久为 1，若 RTCP 开启则要等首包 RTCP 到达才清。按 §1.2 在“首包源确认且标志清除后重评估 eligibility 一次”，此时 §2 item 3 仍因 `RTCP_AUTOADJ=1` 拒绝，且只重评估一次后会话留在 legacy。默认生产配置（AUTOADJ 开启）下 §1.2 的初始等待机制基本失效，与“默认可用 fast”目标/测试矩阵冲突。
- **具体修复建议**：不要对 `RTCP_AUTOADJ` 做无条件拒绝。冻结精确状态机：RTP 源确认后既接受 `AUTOADJ=0 && (RTCP_AUTOADJ==0 || RTCP disabled || RTCP source already locked)`，或在进入 handoff 前由 coordinator 以明确规则清除 / 重新评估 `RTCP_AUTOADJ`（同时确保 RTCP 源锁定的地址端口等于 legacy 确认后的 `rtcp_remote_addr`，并保持 `RTP_BUG_ALWAYS_AUTO_ADJUST` 已被 `rtp_bugs==0` 排除）；为“AUTOADJ 默认开启 + RTCP-off/on + 首包源确认/超时/始终未确认”分别加正负 eligibility 与重评估次数测试。

#### V4-03 [High] `SWITCH_EVENT_RECV_RTCP_MESSAGE` legacy 语义描述错误：并非任意 RTCP 触发，且有合并/陈旧字段行为

- **证据**：`redesign-v4.md:177-181`（“该事件在 legacy `switch_core_media_read_frame` 无条件由收到的 RTCP 触发，与 `fire_rtcp_events` 无关”；要求 lane 对“合法包”产出 `switch_rtcp_frame_t` 入队，session 按 legacy 字段名/格式 fire）；`src/switch_rtp.c:7899-8166`（仅 `type == SR || RR` 分支执行并在 `:8164` 置 `rtcp_fresh_frame = 1`；SDES/BYE/APP/FB 等不置 fresh）、`:9341-9349`（`switch_rtcp_zerocopy_read_frame` 只在 fresh 时返回成功并消费一次）、`src/switch_core_media.c:2981-3056`（由此才创建并 fire `SWITCH_EVENT_RECV_RTCP_MESSAGE`）；另 `:7967-7990`（RR 分支未 memset `rtcp_frame`，旧字段保留、仅更新 report blocks/EMA `loss_avg`/RTT 等状态）、`:8164`（fresh 是单一 bool，同一 read 窗口内多个 SR/RR 会被覆盖合并，只产生一次事件）。
- **触发与影响**：若按 v4 文本“任意合法 RTCP 包入队并 fire”，fast 会对 SDES/BYE/APP/RTPFB 等额外 fire legacy 从不产生的事件；若队列逐报告块入队，又会与 legacy 的单 bool 合并/最新帧行为不同；此外 RR 的 `rtcp_frame.ssrc/ntp/...` 保留上次 SR 值以及 `loss_avg` EMA、`rtt_avg`、`report_count`/`MAX_REPORT_BLOCKS` 截断等状态若不逐项复刻，事件字段 oracle 必然不等。`Last-RTP-Timestamp/RTP-Rate` legacy 取事件生成时的 `engine->read_frame.timestamp/rate`（`src/switch_core_media.c:3014-3020`），与 v4 的“接收时快照”也存在时点差异。
- **具体修复建议**：把事件语义冻结为 legacy fresh-frame 规则：仅含 SR/RR（及复合包中更新 `rtcp_frame` 的结果）才入队/触发；明确每次 datagram 内多 SR/RR、同一 poll 窗口多次 RTCP 的合并规则（复刻 single-fresh 或明确声明有意改为逐事件并写入事件 oracle 期望）；完整定义解析辅助对 `rtcp_frame` 的持久字段/EMA/RTT/`report_count`/`MAX_REPORT_BLOCKS` 更新与 lane/session 所有权；冻结 `Last-RTP-Timestamp/RTP-Rate` 是取 lane 接收时最后合法 RTP 头还是 legacy 最后 `read_frame` 值，并在 oracle 中给出差异/容差；补 SDES-only、BYE-only、SR+SDES compound、连续两 SR/RR 负向/正向用例。

#### V4-04 [Medium] RTCP 源地址/version/解析校验与 legacy 行为存在未声明偏离，且与“legacy 事件/超时对照”冲突

- **证据**：`redesign-v4.md:186-189`（“RTCP 源地址校验与 RTP 同族锁定”）、`:214-216`（合法 RTCP 需源锁定/长度/version/解析通过才更新 `last_activity`）、`:158-163`（RTCP oracle 含 legacy normal bridge 事件语义对照，未将源/version 校验列为有意差异）；`src/switch_rtp.c:8256-8259`（`read_rtcp_packet` 直接 `recvfrom` 到 `rtcp_from_addr`，除 `RTCP_AUTOADJ` 分支外不与 `rtcp_remote_addr` 比较源）、`:8315-8355`（仅在 `RTCP_AUTOADJ` 置位时比较/调整）、`:8187-8198`（version 0 的 RTCP 返回 `SWITCH_STATUS_SUCCESS`）、`:8804-8805`（只要 `rtcp_status == SUCCESS` 即重置 media timer）；`:6970-6972` 对 RTP 的 malformed 差异已声明，但 RTCP 侧未声明。
- **触发与影响**：legacy proxy/normal 会接受任意源地址的 RTCP、把 version 0 视为 success 并重置 `last_media`（可能被伪造 RTCP 续命，且 fire 条件/统计更新路径与 fast 不同）；v4 的“同族锁定 + 严格 version/解析通过才更新”是安全修正，但未像 RTP `last_activity` 那样列为有意安全差异，导致“与 legacy 事件语义对照/超时 oracle”无法定义假冒源、version 0、截断 RTCP 的期望。另 v4 未冻结源锁定的比较对象是精确 `IP:port`（`rtcp_remote_addr`）还是仅 IP，以及 `RTCP_AUTOADJ` 排除后 legacy 已调整的 `rtcp_remote_addr` 如何进入 fast snapshot。
- **具体修复建议**：显式写入“有意安全差异”表：fast 丢弃源不匹配/version≠2/非法长度/非法 type 的 RTCP 且不更新 `last_activity`，legacy 会接受任意源/version 0 并重置 timer（若选择安全修正），并给出对应负向注入 oracle；仍要求合法 RTCP 的事件/统计字段与 legacy SR/RR 解析一致。冻结源锁定为 `rtcp_remote_addr` 精确地址+端口（与 SDP/legacy 确认后值一致），在 pair_add 快照传入，并补 RTCP-only 流、伪造源、version 0、截断/复合非法包用例。

#### V4-05 [High] 进入 fast 时缺少 legacy 流状态快照/种子，退出快照字段和字段映射也不完整

- **证据**：`redesign-v4.md:29-30`（要求 answered、bridge、lead frames/media ack/display、CCS_ACTIVE 后才允许发起握手；即 legacy proxy 已转发过 RTP）、`:286-292`（`pair_add` 只携带 handles/generation/`immutable_cfg_snapshot`/`eligibility_snapshot`）、`:309-314`（仅定义 quiesce 回交快照字段）；`src/switch_rtp.c:5208-5209`（seq/SSRC 初始随机）、`:10076-10084`（legacy proxy 写分支 `send_msg->header.ssrc = htonl(rtp_session->ssrc); seq = htons(++rtp_session->seq)`，seq 预自增）、`:10120-10123`（outbound 成功统计）、`:7551-7562`（inbound 统计）；`src/switch_ivr_bridge.c:558,611,775`（lead frames/media ack/display gate）。
- **触发与影响**：因为进入 fast 时 legacy 已经可能发送/接收过 RTP，若 lane 自行选新 SSRC/seq 起算或从零统计，对端会看到流 SSRC/seq 跳变，CDR/RTCP SR `packet_count/octet_count`、inbound/outbound stats 会丢失握手前基线；若把 snapshot 的“下一 seq”直接写入 `rtp_session->seq` 供 legacy 预自增，回交首个包又会跳 1。退出快照还缺 legacy 继续运行所需的内部状态：`check_jitter`/`do_mos` 的 `jitter_lead/consecutive_flaws/old_mean/next_stat_check_time/bad_stream/recovering_stream/clean_stream`、`last_seq/last_read_ts/prev_read_ts`、`missed_count`、`last_media`（微秒 epoch）到 `last_activity_ns`（单调纳秒）的换算、`rtcp_sent_packets/rtcp_frame/rtcp_fresh_frame/send_rr` 等；仅写“stats 全字段/last_media”不足以无跳变恢复。
- **具体修复建议**：冻结双向快照事务：A/B 暂停后、`pair_add` 前，在 coordinator 锁下从两 leg `switch_rtp_t` 原子抓取初始状态（`rtp_session->ssrc`、最后已发 seq、`last_write_ts`、`last_rtp_hdr`、inbound/outbound/rtcp stats 全字段、jitter/MOS 内部状态、RTCP 周期/peer/LSR/fresh 状态、`last_media` 换算值、remote/src addr、generation）作为 `pair_add` 输入，lane 首包 SSRC 必须等于 legacy `ssrc`、首包 seq = last_seq + 1（16-bit 回绕），stats 从 legacy 基线续写；退出回交按反向精确映射，明确 `rtp_session->seq = 最后已发 seq`（不是下一 seq），并给首包无跳变/无重复/无丢包、SR pc/oc 连续、CDR/stats 连续的双向切换测试。快照字段清单按 `switch_rtp_t` 使用点逐项核对补齐。

#### V4-06 [Medium] SR/RR 判定计数、SR 累计字段、首 4 包 cadence 与发送失败/周期重置未冻结

- **证据**：`redesign-v4.md:164-175`（“仅当 `successful_sent_packet_count > 0` 发送 SR 否则 RR（与 legacy `!sent_pkt_count` 判断一致但计数按 fast 实际成功发送维护）”；SR 字段 `packet_count = 成功 sendto 的 RTP 包数（每流起始计数）`；`tx_ctl` 发送成功才计入 RTCP 发送统计）；`src/switch_rtp.c:2854`（legacy 用 `!stats.rtcp.sent_pkt_count` 判 RR）、`:9932-9937`（每次成功 RTP 写 `sent_pkt_count++`）、`:2879`（发送 SR 后 `sent_pkt_count = 0`，即“上次报告以来”计数）、`:1950-1952`（SR `ts=last_write_ts`、`pc=outbound.packet_count` 累计、`oc=outbound.raw_bytes - packet_count*12`）、`:5235`（`rtcp_last_sent` 创建立即初始化）、`:2785-2787`（`rtcp_sent_packets < 4` 时周期强制 4000ms）、`:2803`（`> rate` 判周期）、`:3030? -> :3062-3065`（发送前重置 period 字段）、`:3105-3110`（发送失败仍已执行重置路径，但 inbound.period_packet_count 仅成功清零）、`:2838`（发送前 `rtcp_sent_packets++`）。
- **触发与影响**：若 fast 用累计成功发送数决定 SR/RR 且不按 SR 重置，首份 SR 之后即使某周期没有发送 RTP 也会继续发 SR，而 legacy 会发 RR；若同一计数每流清零，则 SR 的 `pc` 又违反 RFC3550 累计语义并与 legacy `outbound.packet_count` 不一致。首 4 包 4000ms cadence 及周期字段重置/失败路径若不同，RTCP-on harness 的 SR/RR 序列/字段统计会与 `legacy normal bridge` 对照不一致，或至少需要明确声明为有意变化。
- **具体修复建议**：拆成两个明确计数器：`sr_pc`（累计成功发送 RTP 包数，SR `pc` 使用，与 `oc` 累计 payload 字节，回绕规则按 32-bit）与 `rtp_since_last_report`（成功发送后自增、发送 SR 后清零，用于 SR/RR 决策，复刻 legacy `sent_pkt_count`）；冻结 RTCP 定时器初值、前 4 次是否保留 4000ms rate、周期比较 `>`/单位、发送失败时 period 字段/统计是否推进（并决定是否声明有意差异），以及 `tx_ctl` 成功/失败对 `rtcp_sent_packets`、`rtcp_last_sent`、SR/RR 计数的影响，纳入 RTCP 字段/序列 oracle。

#### V4-07 [Medium] 超时比较/延迟/快照时效与 legacy 不等价且 v4 内部数值矛盾；挂机原因映射仍不确定

- **证据**：`redesign-v4.md:221-228`（`deadline_ns = last_activity_ns + media_timeout*1e6`，到期“`now - last_activity_ns >= media_timeout*1e6`（用 `>` 与 legacy `check_timeout` 对齐，且以 snapshot 最新值为准）”，并断言检查延迟 ≤10ms、lane 心跳/快照周期 ≤10ms）；`redesign-v4.md:56`（`rtp-dataplane-heartbeat-ms` 默认 50ms）；`redesign-v4.md:263-265`（快照只在控制命令边界/每 10ms deadline/心跳发布）；`src/switch_rtp.c:8364-8383`（`check_timeout` 用整数毫秒 floor 后 `elapsed > media_timeout`）；`:8596-8602,8752-8758`（proxy 无 timer 时 `poll_sec=5`，5 秒 poll 超时才检查 `check_timeout`，实际挂机相对阈值可滞后至约 5s）；`:8689-8699`（同时有 max_missed 时 check_timeout 优先）；`redesign-v4.md:232-242`（socket error 仅写“与 legacy 注入同 cause”，lane fault 仅写“原 hangup cause”，未给 cause 为空时的确定值）。
- **触发与影响**：(1) v4 自述 `>` 对齐却用 `>=`，且 legacy 是 `/1000` floor 后 `>`（首次触发约为 `(ms+1)*1000`，与 `>` ns 阈值不同 1ms 边界）；(2) legacy proxy 无 timer/5s poll 的检测延迟上限约 5s，fast ≤10ms 是行为改进但不具 like-for-like，若 oracle 按“假时钟 ±10ms 对照 legacy 挂机时刻”会把合法 fast 判失败或逼实现人为等待；(3) 快照若按默认 50ms 心跳发布，到期读取的 `last_activity_ns` 可能陈旧：若实际最近包在 deadline 前 50ms 内到达而快照未发布，`now - old_snapshot >= timeout` 会误触发 `MEDIA_TIMEOUT`；若 v4 改为不发布而是每次 deadline 拉取，则需同步协议且不能称“≤10ms”而 still default 50ms heartbeat；(4) socket error/lane fault 在 channel 尚无 cause（`SWITCH_CAUSE_NONE`）时无法执行“原 hangup cause”，V3-04 要求的完整映射仍未落地。
- **具体修复建议**：冻结统一阈值公式（建议严格按 legacy ns 近似并注明边界，如 `now - last_activity_ns > timeout*1e6 + 999?` 或明确保留 legacy 整数毫秒 floor 语义并在假时钟 oracle 用精确边界点）；把“fast 最大检测延迟 ≤10ms”声明为相对 legacy 5s poll 的有意改进，oracle 用“阈值后 [0,10ms] 窗口”单独断言而非直接比较 legacy 墙钟时刻；到期检查必须先向 lane 发同步 `snapshot_request`（或读取带 epoch/原子的最新 `last_activity`）并仅用该响应值判断，若未超时则按最新值重排 deadline，同时把 §5.1“快照周期 ≤10ms”与 §1.3 heartbeat 默认 50ms 统一；补 `media_timeout` only / RTCP-only / 无流量后恢复 / 快照陈旧窗口假时钟用例；给出 `switch_channel_hangup` 的确定 cause 表（socket error、POLLERR/EBADF、lane fault、quarantine 各明确 cause 或明确复用现有 channel cause 的优先级）。

#### V4-08 [Medium] RTP 有意偏离与唯一 legacy oracle 的差分规则未闭合；PT 映射表述与 legacy 不一致；lane 降级通知/批内处理未定义

- **证据**：`redesign-v4.md:119-143`（CC/X/P 明确标注安全边界与 legacy 畸形透传有意差异，sendto EAGAIN/ENOBUFS 明确标注 R-08 有意差异，但 bad PT 3 包/100ms 降级、payload 长度不符立即降级未标为相对 legacy proxy 的有意差异；PT 映射写“PT 保持协商值”）、`:518-545`（§8.3 要求差分 oracle“同一输入流并行跑 real legacy proxy 与 new dataplane，逐包比较归一化映射”，负向/注入用例仅笼统“单独标记 allowed 字段”）；`src/switch_rtp.c:7148-7152`（legacy proxy 跳过 PT 校验）、`:10076-10084`（legacy proxy audio 不改写 header.pt、仅 video 在 `payload>0` 时改写；写入 SSRC/预自增 seq，ts/marker 保留）、`:10057-10124`（非法长度/PT/CC/X/P 不检查直接转发）；`redesign-v4.md:126-130,144-147`（bad_pt/payload_len 降级与 quiesce 丢弃规则）；v4 §4.2 只给 RTCP 溢出可靠故障位，未给 RTP 侧 `PAYLOAD_LEN`/`bad_pt` 降级通知路径。
- **触发与影响**：legacy proxy 对合法 RTP 头但未知 PT 或非 20ms 帧长会原样转发给对端；fast 丢弃首包/降级，首包及降级过渡必然不同，若差分 oracle 只按“allowed 字段”笼统处理，无法判定第一包应“legacy 有输出/fast 丢弃”、降级后剩余已读批量包由谁处理、输出 seq/RTCP SR `packet_count` 如何变化。PT 若协商双方同时列出 PCMU/PCMA，legacy audio 输出 PT = 输入 PT；“保持协商值”若被实现成改写为 `cur_payload_map->pt` 会破坏差分。`bad_pt` 3 包/100ms 窗口未定义滑动/固定、跨 poll 累积、单个源突发是否可能被恶意打落 fast（永久 `LEGACY_PERMANENT` 是 DoS 放大点）；lane 检测到 `PAYLOAD_LEN`/`bad_pt` 后若无可靠 fault bit 唤醒 coordinator，session 可能长期停在 fast 不降级（`media_timeout` 可能为 0）。
- **具体修复建议**：在 §3/§8.3 增加“相对 legacy proxy 的有意偏离表”，每项给 legacy 行为/fast 行为/首包与过渡 seq/stat/RTCP 期望/oracle 判定（CC/X/P、短包、version、bad PT、bad_frame_len、sendto 失败、quiesce、input SSRC 变化）；明确 PT 输出为“输入 PT 原样保留且必须命中白名单”，单 PT→固定值等价，多 PT 协商是否拒绝或逐包保留输入 PT 并冻结白名单集合；明确 `bad_pt` 窗口算法（滑动/固定起点、每 leg 计数、阈值）与是否允许单源单包触发延迟降级；为 lane 侧 `PAYLOAD_LEN`/bad_pt 阈值降级增加与 RTCP 溢出同级的不可溢出 `DOWNGRADE_REQUIRED`/reliable fault bit + eventfd 唤醒 + coordinator 串行 quiesce，并冻结同批 `recvmmsg` 后续包（按 §3 quiesce 丢弃不耗 seq）、降级后 socket 残余包归 legacy 的衔接 oracle。

#### V4-09 [Medium] Eligibility 引用了不存在查询 API，且未明确“pair 双腿同时判定”与 B 腿独有变量/标志

- **证据**：`redesign-v4.md:72-78`（§2 item 1 “`switch_core_session_passthru()` 为 false”；item 3 未把 `SWITCH_RTP_FLAG_PASSTHRU` 列入拒绝）；`src/switch_core_media.c:15032-15051`（`switch_core_session_passthru` 是 `void` setter，仅当 `disable_<type>_jb_during_passthru` 变量为真时 set/clear `SWITCH_RTP_FLAG_PASSTHRU`）；`src/switch_ivr_bridge.c:513-522`（非转码 bridge 每轮调用 `switch_core_session_passthru(..., SWITCH_TRUE)`）、`:406,410,661`（`bridge_pre_execute_app`/`CF_BYPASS_MEDIA_AFTER_BRIDGE` 取 chan_a，但 `bypass_media_after_bridge` 检查 chan_b flag）、`:1777-1778`（caller 的 `bridge_pre_execute_bleg_app` 复制到 peer `bridge_pre_execute_app`）；v4 §2 通篇以单数 `switch_media_plane_eligible()` 描述，未明确 A/B 两腿及 endpoint/模块级条件必须同时满足（§6.1 step 3 只写 lane 校验 handles/fd/family/generation/immutable）。
- **触发与影响**：设计者无法按字面实现 item 1（无 getter）；若把“passthru 为 false”误实现为禁止 bridge 调用或漏判 `SWITCH_RTP_FLAG_PASSTHRU`，可能误拒绝合法 proxy 会话或放进带 `disable_audio_jb_during_passthru` 的会话。若只评估 A 腿，B 腿独有的 `CF_BYPASS_MEDIA_AFTER_BRIDGE`、`bridge_pre_execute_app`（由 bleg_app 复制）、`CF_HOLD`/`CF_SUSPEND`/`CF_ACCEPT_CNG`、`sock_input/rtp_session` 状态或 `rtcp_*` 不满足时可能产生 half-relay/错误进入 fast。
- **具体修复建议**：把 item 1 改为明确字段谓词：`SWITCH_RTP_FLAG_PASSTHRU == 0`（双腿），并排除 `disable_audio_jb_during_passthru` 或说明其设 flag 时按拒绝处理；把 `switch_media_plane_eligible(pair/legA/legB)` 定义为双腿对称检查（通道 flags/vars、event_hooks、rtp flags/bugs/jb/rtcp sockets/codec/ptime/flow、endpoint/io_routines、bug list），明确 B 腿变量与 A 腿同样拒绝，并在负向矩阵中增加“仅 B 腿置位”的每个关键条件测试（`CF_BYPASS_MEDIA_AFTER_BRIDGE`、`bridge_pre_execute_bleg_app` 复制后的 `bridge_pre_execute_app`、`CF_HOLD`、`CF_ACCEPT_CNG`、RTCP 关闭/异常 fd 等）。

#### V4-10 [Medium] Handoff 状态机文字自相矛盾（FAST_ENTER 前不得回 legacy vs 失败时 RESUME_LEGACY），且 BREAK 唤醒语义需明确

- **证据**：`redesign-v4.md:281-285`（§6.1 step 2“B 在任何时刻不得在未收到 `FAST_ENTER(token)` 前回到 legacy read/write”）；`redesign-v4.md:293-297`（step 4 失败/超时回滚“A 发 `RESUME_LEGACY` 使 B 恢复 legacy bridge（或挂机）”）；`src/switch_core_io.c` read_frame 返回 BREAK 可被 bridge 视作可接受（`src/include/switch_utils.h:1082`: `SWITCH_READ_ACCEPTABLE` 包含 `SWITCH_STATUS_BREAK`；`src/switch_ivr_bridge.c:799-815` 会在 BREAK 后继续循环调用 read_frame），且 `switch_ivr_bridge.c:558-611` 多处以 `read_frame_count`/media ack 做等待 gate。
- **触发与影响**：step 2 的绝对禁止使 step 4 的 `RESUME_LEGACY` 成为非法转移（实现者若严格按 step 2 会在失败回滚时卡死/挂机而非恢复 legacy；若按 step 4 恢复又违反 step 2）；B 线程被控制 eventfd 唤醒使 `read_frame` 返回 `SWITCH_STATUS_BREAK` 后，现有 audio_bridge_thread 将 BREAK 视为可接受并继续循环，需在循环入口/read 返回值处增加明确的暂停状态检查与 token/generation 校验，否则会再次调用 legacy read/write，与“paused”语义冲突。
- **具体修复建议**：将 step 2 文案改为“未收到 `FAST_ENTER(token)` 或 `RESUME_LEGACY(token)`（或 hangup）前不得恢复 legacy read/write”；冻结暂停检查点在 `audio_bridge_thread` 每轮 top（在调用 read/write 前检查 coordinator 状态/token，BREAK 仅作为唤醒信号，不进入 bridge 结束分支）；明确失败回滚、迟到 PAUSE_ACK、A 超时后 B 迟到暂停/恢复的 token/generation 与幂等规则，补双端竞争/超时/迟到消息测试。

#### V4-11 [Low] 统计快照字段语义、`do_mos` 副作用与 `error_log` ring 对照规则未冻结

- **证据**：`redesign-v4.md:244-265`（列出 `switch_rtp_numbers_t`/`switch_rtcp_numbers_t` 字段并按“legacy golden 逐字段对照”为约定，使用 lane 预分配 error ring，`do_mos` 只在 session 读副本计算）；`src/include/switch_types.h:683-753`（结构字段）；`src/switch_rtp.c:7551-7562`（legacy proxy inbound 对完整 datagram 记 `raw_bytes/media_bytes/media_packet_count/packet_count`）、`:10120-10123`（proxy outbound 同样按完整包长记 `raw_bytes/media_bytes/media_packet_count/packet_count`；SR `oc` 用 `raw_bytes - packet_count*12`，`:1950-1952`）、`:1714-1758`（`do_mos` 会修改 `consecutive_flaws/flaws/error_log` 并计算 R/MOS）、`:10238-10252`（legacy `switch_rtp_get_stats` 在 `flag_mutex` 内对共享 stats 调 `do_mos`，且无 pool 时返回共享指针）。
- **触发与影响**：若 fast 按 payload 字节而非完整 RTP datagram 计 `media_bytes/raw_bytes`，或按 payload 长度计算 SR `oc`/`packet_count` 基线，与 legacy golden 逐字段对照必然不等；quiesce/降级/sendto 失败/丢弃包是否计入 inbound/outbound 哪些计数未定义；legacy `get_stats` 的 `do_mos` 会写共享状态（重复读 stats 会增 flaw penalty），v4 改成只读副本是行为差异；error_log 从动态链表改为固定 8 槽 ring，快照对照需定义等价比较（start/stop/flaws/consecutive_flaws/截断/排序）。此外 `do_mos`/`check_jitter` 抽取“无锁纯函数”与 legacy 日志/error_log 分配/bad_stream 维护的等价边界未定义。
- **具体修复建议**：为每个快照字段补“更新事件/单位/是否含 RTP 头/失败与丢弃是否计入/回绕规则”表（至少 raw_bytes、media_bytes、packet_count、media_packet_count、recv_te/cng 分类、inbound/outbound 与 RTCP period/pc/oc）；明确 `do_mos` 不在共享 stats 写回的差异及 golden 比较只对输入快照调用纯函数；冻结 error_log ring 的容量、保留顺序、stop 时间与 golden 映射（或按等价事件序列比较）；补计数与 CDR/MOS/stats 快照逐字段测试。

#### V4-12 [Low] 内部一致性与实现契约两处缺口：seqlock 非原子字段与 RTCP/RTP fd token 区分

- **证据**：`redesign-v4.md:398-403`（先规定“所有跨线程共享控制变量/指针/索引/计数版本必须是 C11 `_Atomic`，禁止普通/volatile 双写”，随后 seqlock 写者“写字段（非原子但单写者）→ release 偶数”，读者 acquire 读同一非原子字段）；`:358-363`（token 仅 `((uint64_t)generation << 32) | slot_index`）、`:186-189,193-203`（lane 同时 poll RTP fd 与独立 `rtcp_sock_input`）；v4 §1.1 要求 RTCP 独立 socket、§4.1 要求 lane 处理 RTCP fd。
- **触发与影响**：seqlock 对非原子字段的并发读写是 C11 数据竞争（UB/TSAN 报错），与 v4 自己要求 `_Atomic` 和阶段 1 TSAN gate 冲突；如果 RTP fd 与 RTCP fd 共享同一 `slot_index` 且 token 不携带 fd kind，poll 返回事件无法仅凭 token 判定是 RTP 还是 RTCP 数据（易将 RTCP 包送入 RTP 解析/转发或反之），且 `max-legs-per-lane` 预算、fd 活跃检查、retire/close 都需按 fd 粒度而非 leg 粒度。
- **具体修复建议**：把快照字段改为原子发布（每字段 `_Atomic` 或 per-lane 双缓冲+原子指针/引用计数/RCU，使读写无 C11 data race 且满足 TSAN）；RTCP fd 使用独立 slot（或 token 编码 fd kind 位并保证 slot 表按 fd 唯一），明确 RTP/RTCP slot 的 generation、retire/close、事件分发与预算计数，补同一 leg RTP/RTCP 同轮事件与旧 token 负向测试。

### 第四轮更新 Verdict

**ACCEPT WITH CHANGES**

v4 已关闭 V3-02/V3-03（契约层面）/V3-07，并将 V3-01/V3-04/V3-05/V3-06 大幅推进（RTCP 有意修正框架、handoff/quiesce seq 规则、Stage 1 差分/oracle 门禁、Owner 10x 固定目标均保留）；但 V4-01（`media_timeout` 与 `max_missed_packets` eligibility 互斥使 fast 超时契约不可达）、V4-02（`RTCP_AUTOADJ` 拒绝使默认 AUTOADJ 初始等待失效）、V4-03（RECV_RTCP_MESSAGE 仅 SR/RR 触发及合并/字段语义误述）与 V4-05（进入 fast 无 legacy 状态种子、退出快照字段不完整）为进入阶段 1 前必须修正的协议/契约问题；V4-04、V4-06、V4-07、V4-08、V4-09、V4-10 需同步冻结；V4-11/V4-12 为收敛项。建议按以上修复后进入阶段 1 编码，不改变 Owner 10x 门槛。

## 第四轮复核（v4.1）

复核对象：`docs/review/media-dataplane/redesign-v4.1.md`（2026-12-15，`v4.1 > v4`，基线 `831329c032`）。对照 `src/switch_rtp.c`、`src/switch_core_media.c`、`src/switch_ivr_bridge.c`、`src/switch_core_io.c`、`src/include/switch_types.h` 做只读快速复核；未修改其他文件。Owner 10x 口径（不放宽、不降档，Linux 2000/5000 calls 固定目标）在 v4.1 §前言/§7/§8 保留，本复核不提出任何降档建议。

### V4-01..V4-12 逐项状态（v4.1）

| 编号 | 状态（v4.1） | 复核结论与残余 |
|---|---|---|
| V4-01 `media_timeout`/`max_missed` 来源 | **关闭（实现点需落地）** | v4.1 §2（`:37-45`）引入 `max_missed_explicit`，明确显式 `rtp_timeout_sec`/用户 setter 为 true，`check_media_timeout_params()` 由 `media_timeout` 派生为 false；eligibility 拒绝 explicit>0、允许 `media_timeout>0 && !explicit`（即使派生 `max_missed_packets>0`），fast 不消费 max_missed。实现时需同步更新全部 setter 调用点（`switch_core_media.c:2793` 派生、`:2948,9015` `rtp_timeout_sec` 显式、`:5343` recvonly 清零、`:6551,6626,12780,12793` hold/unhold）避免把派生/恢复调用误标 explicit；hold 已由 eligibility 排除。协议矛盾已解除。 |
| V4-02 AUTOADJ+RTCP_AUTOADJ 确认路径 | **未关闭（残余 V4.1-01 [High]）** | v4.1 §2（`:46-52`）要求 AUTOADJ/RTCP_AUTOADJ 均清除且“真实源确认”后复评，但代码中 `RTCP_AUTOADJ` 只在收到 RTCP 且匹配时才清（`switch_rtp.c:8315-8351`），RTCP 关闭时永不清理；且源等于 SDP 的普通非 NAT 确认路径只清 AUTOADJ、`auto_adj_used=0`，未纳入 v4.1 的确认判定；窗口过期与正常确认都只清 AUTOADJ，需显式确认标志区分。 |
| V4-03 RECV_RTCP_MESSAGE fresh/字段语义 | **基本关闭（残余 LOW，V4.1-05）** | v4.1 §4（`:211-220`）修正为仅 SR/RR（含复合包解析结果）置 fresh 入队/触发，SDES/BYE/APP/FB 不触发；明确 RR 保留上次 SR 字段、loss_avg EMA、rtt_avg、report_count/MAX_REPORT_BLOCKS 截断及 Last-RTP-Timestamp/RTP-Rate 对应快照。残余：跨 poll/ring 多事件的合并边界需与 legacy 单 fresh bool 明确（见 V4.1-05）。 |
| V4-04 RTCP 校验有意差异 | **关闭** | v4.1 §4（`:221-225`）冻结 fast 对源地址（精确 `rtcp_remote_addr` IP:port，seed 取得）/version!=2/长度类型非法 RTCP 的安全丢弃且不更新 last_activity/统计/事件；明确 legacy 任意源/version 0 可 success 并重置 timer（对应 `switch_rtp.c:8187-8198,8256-8359,8804-8805`），oracle 分列 legacy 原始与 fast 安全丢弃 allowed difference，并覆盖伪造源/version0/截断/复合非法包案例。 |
| V4-05 seed/exit 状态快照 | **基本关闭（残余 LOW，V4.1-03/07）** | v4.1 §6（`:257-269`）补齐 pair_add seed 与退出回交全字段（ssrc/最后 seq/last_write_ts/last_rtp_hdr/stats/jitter-MOS 内部状态/RTCP 状态/addr/generation）、首包 seq=last+1、回交 `rtp_session->seq=last_sent_seq`（匹配 legacy 预自增）及双向连续性测试；§3（`:72-74`）定义 last_media 单调换算。残余：`last_media==0` 哨兵语义被换算成有限时间，需保留 sentinel（V4.1-03）。 |
| V4-06 SR/RR 双计数/cadence/lane RTCP tx | **基本关闭（残余 LOW，V4.1-04）** | v4.1 §4（`:199-210`）将 RTCP 构造与发送移入 lane 事务：session 仅发 `rtcp_generate_tx`，lane 冻结入向统计构造 SR/RR/SDES，成功后原子更新 stats.rtcp/`rtcp_sent_packets`/`rtcp_last_sent`/period/`rtp_since_last_report=0`；拆分 `sr_packet_count_total` 与 `rtp_since_last_report`，保留前 4 次 4000ms cadence。残余：发送失败时 `rtcp_sent_packets/rtcp_last_sent/period/last_rpt_*` 与 legacy 预发送更新的取舍仍留给 oracle 而非冻结决定；新关键命令未列入 §4 保留区（V4.1-04）。 |
| V4-07 时间比较边界/oracle/hangup | **基本关闭（残余 MEDIUM，V4.1-03）** | v4.1 §3（`:70-94`）改 `_Atomic last_activity_ns`、整数毫秒 floor 后 `elapsed_ms > media_timeout` 对齐 legacy `check_timeout`、声明 ≤10ms 相对 legacy 5s poll 的有意改进并以 [0,10ms] 窗口 oracle、heartbeat 默认改 10ms、挂机 cause 明确表（NONE→NORMAL_CLEARING + fault_reason）。残余：到期未超时“按最新值重排 deadline”未给公式，在对齐 `>` 语义时若 deadline 设为 `last_activity + timeout*1e6` 会在 `elapsed_ms == timeout` 处零延迟重排自旋；需冻结 `(timeout+1)*1e6` 或等价边界重排（V4.1-03）。 |
| V4-08 RTP 偏离矩阵/bad_pt+frame_len/fault bit | **未完全关闭（残余 MEDIUM，V4.1-02）** | v4.1 §6（`:270-287`）新增偏离矩阵、每 leg 100ms 滑动窗口 3 个合法 RTP 头异常包（bad_pt/bad_frame_len）触发 `DOWNGRADE_REQUIRED`/reliable fault bit + coordinator quiesce、同批 quiesce 丢弃不耗 seq、PT 输入原样保留/多 PT 拒绝、sendto 瞬态/硬错误分类。但矩阵对 legacy proxy 行为描述有误：声称 5..11B 短包/version!=2 “legacy proxy 原样转发”，实际 legacy version!=2 因 `!has_rtp` 被清零丢弃（`switch_rtp.c:7305-7310`），5..11B 在 `switch_rtp_zerocopy_read_frame` 清空 packet 并返回 BREAK（`switch_rtp.c:9366-9396`），core media 在 `switch_core_media.c:2882-2884` 退出不转发；仅 CC/X/P、未知 PT、帧长不符会原样转发（`switch_rtp.c:7148-7152,9024-9042,10076-10084`）。该错误会污染差分 oracle 期望，需修正矩阵后闭合。 |
| V4-09 eligibility 精确字段/双腿 | **关闭** | v4.1 §2（`:53-66`）以 `te/recv_te/cng_pt` 双端哨兵、`INVALID_PT` helper、`SWITCH_RTP_FLAG_PASSTHRU` 标志代替不存在的 setter 判断，补充音频 only 拒绝 video/text flags/engines/event_hooks，明确 pair A/B 双腿独立全部条件满足；B 腿独有变量/flags 已覆盖。 |
| V4-10 handoff 文案 | **基本关闭（残余 LOW，V4.1-07）** | v4.1 §1（`:22-24`）修正 FAST_ENTER 与 RESUME_LEGACY 矛盾，明确只在 FAST_RELAY 且无 quiesce 时禁止回 legacy；`switch_rtp_break` FAST 下改为无 socket 副作用 control wake；coordinator 选择 originator/字典序规则明确。残余：audio_bridge_thread 暂停检查点及 `SWITCH_STATUS_BREAK`（`SWITCH_READ_ACCEPTABLE` 视为可接受，`switch_utils.h:1082`）不会被误走回 legacy read/write 的 hook 仍需明确（V4.1-07）。 |
| V4-11 stats 字段语义 | **未完全关闭（残余 LOW，V4.1-06）** | v4.1 补齐 seed/exit 统计字段与全 `_Atomic` 快照，但仍未给 `raw_bytes/media_bytes/packet_count/media_packet_count/inbound/outbound` 更新事件与完整 datagram vs payload 口径（legacy proxy 按完整包长：`switch_rtp.c:7551-7562,10120-10123`；SR `oc` 公式 `raw_bytes - packet_count*12`：`:1951-1952`）、`do_mos` 读侧副作用（`:1714-1758,10238-10252`）及 error_log ring 与 legacy 链表 golden 对照规则。 |
| V4-12 seqlock/token | **关闭** | v4.1 §4（`:98-106`）seqlock 改为全字段 `_Atomic` + 版本重试（不返回半更新副本、TSAN 无报告）；token 64-bit `slot:16|role:3|generation:45`（`:147-158`），每个 polled fd 独立 slot、校验 role/generation/kqueue ident，RTCP output 非 poll 仅登记 ownership/budget，解决 RTP/RTCP fd 事件区分与旧事件误投递。 |

### v4.1 残余 Findings（V4.1-xx）

#### V4.1-01 [High] AUTOADJ/RTCP_AUTOADJ 确认路径仍未闭合（RTCP-off 与普通同址确认会卡死 wait）

- **证据**：`redesign-v4.1.md:46-52`（要求 `AUTOADJ`、`RTCP_AUTOADJ` 均清除且“真实源确认：收到与 SDP 初始 `remote_addr` 不同且经 legacy `set_remote_address` 锁定的合法 RTP 源，或 `auto_adj_used` 由该确认路径置位”后才复评；窗口自然过期/仍置位→永久 legacy）；`src/switch_core_media.c:8772-8775`（proxy 默认 flags 置 `AUTOADJ`）；`src/switch_rtp.c:5186`（`switch_rtp_set_flags` 逐 flag 设置）；`src/switch_rtp.c:6131-6142`（设置 `AUTOADJ` 同时置 `RTCP_AUTOADJ=1`）；`:8935-8954`（源不等于 SDP 时走 `set_remote_address` 并 `auto_adj_used=1`，仅清 `AUTOADJ`；源等于 SDP 时日志 confirmed、仅清 `AUTOADJ`、`auto_adj_used=0`）；`:8960-8967`（`autoadj_window` 过期只清 `AUTOADJ`）；`:8315-8351`（`RTCP_AUTOADJ` 仅在 RTCP 收包且地址匹配时清；RTCP 关闭时不执行）。
- **触发与影响**：
  1. **RTCP-off**：`RTCP_AUTOADJ` 被 `AUTOADJ` 隐式置 1 后没有任何路径清除；v4.1 要求两标志均清除才复评，所有默认 AUTOADJ + RTCP-off 呼叫永远无法满足，且 `autoadj_window` 在 RTP 确认后因 `AUTOADJ` 已清而停止递减，wait 状态无明确超时收敛，既不能进 fast 也不一定转 `LEGACY_PERMANENT`。
  2. **RTCP-on 普通呼叫**：首包 RTCP 到达前 `RTCP_AUTOADJ` 仍为 1，会把 fast 进入推迟到对端首包 RTCP（可能数秒或永不到达）。
  3. **非 NAT 同址呼叫**：legacy 正常确认路径是 `switch_cmp_addr(rtp_from_addr, remote_addr)==true` → 清 `AUTOADJ`、`auto_adj_used=0`（`:8951-8956`）；v4.1 “真实源确认”只列“与 SDP 初始 remote_addr 不同且 `set_remote_address` 锁定/`auto_adj_used`”，字面上不承认普通同址确认，可能导致正常呼叫无法通过确认判定或最终按窗口过期判 `LEGACY_PERMANENT`。
  4. 确认与过期在代码中都只表现为 `AUTOADJ=0`，v4.1 增加“窗口自然过期→LEGACY_PERMANENT”必须在 legacy 路径记录显式 `auto_adj_confirmed` 状态，不能仅凭清除后的标志区分。
- **具体修复建议**：冻结并实现显式确认状态机：(a) 在 legacy RTP 确认的两个合法分支（同址 `switch_cmp_addr` 匹配；异址 `autoadj_tally` 达阈值且 `set_remote_address` 成功）都置 `auto_adj_confirmed=true`，窗口过期/未确认只清 wait 不置 confirmed；(b) 明确 `RTCP_AUTOADJ` 生命周期：RTCP 关闭时在 eligibility/wait 判定中视为不适用（或由 coordinator 在 RTP 源确认后以 `rtcp_remote_addr` 已由 SDP/legacy 锁定为前提清除 `RTCP_AUTOADJ`，并保留 RTCP 源精确锁定值进 seed），RTCP 开启时允许“RTP 已确认且 `rtcp_remote_addr` 已锁定”满足等待，同时保留首包 RTCP 源不匹配的安全丢弃/V4-04 规则；(c) eligibility 复评条件改为 `auto_adj_confirmed && AUTOADJ==0 && (RTCP_AUTOADJ==0 || !ENABLE_RTCP)`，窗口到期或 `rtcp_auto_adj_used` 仍为 1 走 `LEGACY_PERMANENT`；补 RTCP-off/RTCP-on、同址（无 NAT）、异址（NAT）、窗口过期、无 RTCP 包、`RTP_BUG_ALWAYS_AUTO_ADJUST` 负向/正向测试。

#### V4.1-02 [Medium] RTP 偏离矩阵对 legacy proxy 行为描述错误（5..11B 短包/version!=2 并非原样转发）

- **证据**：`redesign-v4.1.md:270-277`（矩阵称“5..11B 短包、version!=2、CC/X/P、未知 PT、帧长不符：legacy proxy 原样转发（仅 <5 skip/源检查）”）；`src/switch_rtp.c:7144-7152`（`has_rtp` 仅 version==2；proxy 跳过 PT 校验）、`:7305-7310`（`*bytes && (... || !rtp_session->has_rtp || ...)` 时 `*bytes=0; goto more`，version!=2 被丢弃而非转发）、`:9024-9042`（proxy 置 SFF_PROXY_PACKET 返回 bytes）、`:9354-9396`（`switch_rtp_zerocopy_read_frame` 对 `bytes < rtp_header_len` 清空 `frame->packet=NULL` 并在 `bytes < rtp_header_len` 返回 `SWITCH_STATUS_BREAK`）、`src/switch_core_media.c:2854-2884`（BREAK 走 `goto end`，不返回可转发帧；`switch_core_io.c:212-218` 亦仅在 SUCCESS 走帧路径）；`:10076-10084`（只有通过 proxy write 的帧才会改写 SSRC/seq 发送）。
- **触发与影响**：legacy proxy 实际行为分类为：
  - `<12B`（含 5..11B）：不转发（5..11 在 zerocopy wrapper 返回 BREAK/空 packet，core media 退出；`<5` 在外层循环 skip）；并非“原样转发”；
  - `version!=2`：不转发（`has_rtp=0` 在 read_rtp_packet 清零字节并重读），并非“原样转发”；
  - `CC/X/P`（version=2、来源合法、长度≥12）：legacy proxy 跳过 CC/X/P 校验并转发（header 原样，write 分支仅覆盖 SSRC/seq）；
  - 未知 PT：legacy proxy 跳过 PT 白名单校验并转发；
  - payload 长度≠20ms 但 ≥12：legacy proxy 转发。
  若按 v4.1 矩阵写 Stage 1 差分 oracle，会为短包/version!=2 预测 legacy 有输出而 fast 丢弃，实际 legacy 也无输出/在协议栈更早丢弃，导致 oracle 对“legacy baseline”断言自相矛盾或错误地把真差异记为相等；同时“仅 <5 skip/源检查”忽略 `has_rtp`/长度 wrapper 分支与统计/返回状态差异。
- **具体修复建议**：按上表逐类重写 RTP 偏离矩阵，给出每类 legacy 实际动作/是否消耗 inbound 统计/返回/是否触发处理循环、fast 动作（丢弃/计数/3-in-100ms 降级）、输出 seq/RTCP SR 计数字段期望及差分 oracle 判定；特别为 version!=2、5..11B、<5B、CC/X/P、未知 PT、帧长不符分别加“legacy 与 fast 同输入”基线用例；若 V4.1 仍保留“bad_frame_len 由 v4 的立即降级改为 3/100ms 滑动窗口”，明确其覆盖 v4 并更新 v4 §3 引用，避免两版矛盾。

#### V4.1-03 [Medium] `media_timeout` 重排 deadline 的边界公式与 `last_media==0` 哨兵未闭合

- **证据**：`redesign-v4.1.md:70-80`（按整数毫秒 floor，`elapsed_ms > media_timeout` 才触发；未超时则“按最新值重排 deadline”；last_media==0 按 `now_mono_ns` 处理）；`src/switch_rtp.c:8364-8383`（legacy `elapsed=(now-last)/1000` 整数 floor 后 `elapsed > media_timeout`，即首次满足约在 `now-last >= (timeout+1)*1000us`）；`:8752-8758,8645-8646`（`last_media==0` 时跳过 check_timeout/不触发超时）；`:948-950`（elapsed_media 对 last_media==0 给 MEDIA_TOO_LONG+1 哨兵语义）。
- **触发与影响**：若实现把 deadline 设为 `last_activity_ns + media_timeout*1e6`，到期时 `elapsed_ms == media_timeout`（如 timeout=1000，elapsed=1000ms），按 `>` 不触发；若仍按同一公式以“最新值”重排（last_activity 未更新），deadline 仍是同一时刻，session/lane 会在该边界零延迟反复唤醒自旋，造成 CPU/调度问题且超时永不触发。若改为在 elapsed==timeout 时直接触发则会提前 1ms 违背 v4.1 承诺的 legacy floor 语义，导致假时钟边界 oracle 失败。另一方面，`last_media==0` 被换算为 `now_mono_ns` 后退出回交变回非零时间，改变 legacy“last_media==0 不触发 media_timeout”的语义（若 handoff 时 last_media 尚未被 reset_media_timer 置位，legacy 原本不会超时，fast/回交后会超时）。
- **具体修复建议**：冻结精确 deadline 公式：legacy 等价阈值 `last_activity_ns + (media_timeout + 1)*1e6`（或触发条件为 `now - last_activity >= (timeout+1)*1e6`，并明确与 floor 的 ±1ms 边界），未到期重排使用同一公式且保证 `deadline > now`（必要时 +1ms 退避），假时钟测试覆盖 `timeout*1e6-1`、`timeout*1e6`、`timeout*1e6+1`、`(timeout+1)*1e6` 与 activity_query 并发更新；seed/exit 对 `last_media==0` 保留单独 `last_media_zero`/sentinel 位，回交恢复为 0 而不合成时间。

#### V4.1-04 [Low] RTCP 发送失败/周期重置的具体取舍与新关键命令保留区未冻结

- **证据**：`redesign-v4.1.md:199-210`（仅发送成功后原子更新 stats.rtcp/`rtcp_sent_packets++`/`rtcp_last_sent`/period/`rtp_since_last_report=0`；失败不更新成功统计，“period 是否重置并由 oracle 冻结”；前 4 次 4000ms 保留）；`:125-126`（关键环保留区仅列 quiesce/remove 16、pair_add 16、tx_ctl/reset_activity 32）；`:200` 新关键命令 `rtcp_generate_tx`、`:76` 新 `activity_query` 未列保留区/配额；`src/switch_rtp.c:2837-2838`（legacy 在发送前 `rtcp_last_sent=now; rtcp_sent_packets++`，无论 sendto 成败）、`:3062-3065`（发送前重置 `last_rpt_cycle/last_rpt_ext_seq/last_rpt_ts/period_pkt_count=0`）、`:3105-3110`（失败仅记日志，inbound.period_packet_count 未清零）、`:2795-2798`（`send_rr`/force_send_rr 强制 RR）、`:2850-2854`（RECVONLY/仅接收者发 RR，eligibility 已排除）。
- **触发与影响**：v4.1 将 `rtcp_sent_packets`/`rtcp_last_sent` 定义为成功后更新，与 legacy 发送失败也推进不同；同时 period/`last_rpt_*`/`cum_lost`/`rtcp_rtp_count` 等在生成 report block 时可能已更新，若不冻结“事务内暂存并在成功时提交、失败时回滚或按 legacy 推进”，lane 与 oracle 在 sendto 失败注入下无法确定性对齐；“前 4 次 4000ms”依赖 `rtcp_sent_packets`，失败计数口径不同会改变后续 cadence。`rtcp_generate_tx`/`activity_query` 若不在关键环保留区，可能被普通 tx_ctl 占满导致 RTCP/超时查询降级或阻塞；v4.1 又规定 session 不再自行构造 SR/RR，但未说明 session 侧 `send_rr`/强制 RR 如何通过 `rtcp_generate_tx` 传递（或该路径是否永不使用）。
- **具体修复建议**：冻结 RTCP tx 事务提交/回滚语义：明确成功/失败时 `rtcp_sent_packets`、`rtcp_last_sent`、`period_*`、`last_rpt_*`、`cum_lost`、`rtcp_rtp_count` 各字段的更新时机；若为有意偏离 legacy 失败行为需列入 allowed difference，否则复刻 legacy 预发送推进；把 `rtcp_generate_tx`/`activity_query` 纳入保留槽组（或复用 32 槽组）并做满队测试；明确 `send_rr`/强制 RR 参数从 session 到 `rtcp_generate_tx` 的传递以及失败后的重试/deadline 行为。

#### V4.1-05 [Low] RTCP 事件在 ring 跨条目/跨 poll 的合并边界与 legacy 单 fresh 窗口未明确

- **证据**：`redesign-v4.1.md:211-220`（按 legacy `rtcp_fresh_frame` 规则；同 datagram 多 SR/RR、单 poll 窗口多次 RTCP 的合并/最新帧语义逐项实现）；`:133-139`（每 leg 固定 `rtcp_ring[4]` FIFO，lane 写 head/session drain，quiesce 前 drain）；`:226-229`（每 leg 仅一个 pending bit 合并唤醒）；`src/switch_rtp.c:8164`（单 bool fresh，同一事件消费前后续 SR/RR 覆盖合并）、`src/switch_core_media.c:2981-3056`（session 每次 read_frame 消费一次 fresh 发一个事件）。
- **触发与影响**：v4.1 把“single poll window”限定在 lane poll，但 legacy 的 fresh bool 会一直保留直到 session 下一次 `read_frame` 消费；fast 若在 ring 中为多个 fresh SR/RR 各存一项并 FIFO fire，第一次 session 唤醒 drain 可能连续 fire 多事件，而 legacy 在一个 read 周期内会只 fire 最新一次；反之若 lane 在 poll 内合并而跨 poll 分别入队，会随轮询批边界产生不一致。需要明确合并窗口是“每次 poll 批”还是“直到 session drain（每 leg 仅保留/覆盖最新 fresh）”，否则事件序列 oracle 在连续 SR/RR 注入下无唯一期望。
- **具体修复建议**：冻结每 leg RTCP fresh 事件的合并/排队语义：建议复刻 legacy 为每 leg 持久 single freshest 帧（若 session 未 drain，新 SR/RR 覆盖最新帧并保持一个 pending，或明确声明改为 FIFO 多事件并同步 §8 oracle 期望与消费者兼容性）；明确同 datagram 复合包解析时 SR/RR 顺序与 report block 合并规则，并增加“连续 SR/RR 未 drain 前到达”的事件序列测试。

#### V4.1-06 [Low] 统计字段计数公式、`do_mos` 副作用与 error_log ring golden 仍未冻结

- **证据**：`redesign-v4.1.md:244-265` 继承 v4 全字段快照但未给每字段更新公式；v4.1 `:257-269` 只列 seed/exit 字段；`src/switch_rtp.c:7551-7562`（legacy proxy inbound `raw_bytes/media_bytes/media_packet_count/packet_count` 按完整 datagram；`*bytes` 在 read_rtp_packet 内包含 RTP 头）、`:10120-10123`（proxy outbound 按完整包 bytes 加 `raw_bytes/media_bytes/media_packet_count/packet_count`）、`:1951-1952`（SR `oc = outbound.raw_bytes - outbound.packet_count*12`，依赖 raw_bytes 包含 12B 头）、`:1714-1758`（`do_mos` 会修改 `consecutive_flaws/flaws/error_log` 并计算 R/MOS）、`:10238-10252`（legacy `get_stats` 拿 flag_mutex 后对共享 stats 调 `do_mos`）。
- **触发与影响**：v4.1 的 seed/exit 与 seqlock 已定义数据结构，但 fast 的丢弃包（bad_pt/bad_frame_len/source/quiesce/tx_drops）、sendto 失败、成功转发的 inbound/outbound 统计归属未列出；若 fast 用 payload 字节而非完整 datagram 计算 `raw_bytes/media_bytes`，回交 legacy 后 SR `oc` 公式与 `stats` golden 对照会偏 12B/包；`do_mos` 在 legacy `get_stats` 会改变共享状态（重复调用增加 flaw penalty），fast 只在 session 副本计算需列为差异；error_log 固定 ring 与 legacy 动态链表（start/stop/flaws/consecutive_flaws、截断/保留顺序）golden 映射未定义。
- **具体修复建议**：补统计字段更新表（事件/是否含 RTP 头/单位/失败与丢弃是否计数/回绕），明确 fast 与 legacy proxy 一致按完整 datagram 记 `raw_bytes/media_bytes/media_packet_count/packet_count`（或列出有意差异）；说明 `do_mos` 只对输入副本执行且不回写 lane/session stats；定义 error_log ring 容量、排序、stop 语义与 golden 比较规则；把统计/CDR/MOS 逐字段用例接入 Stage 1 oracle。

#### V4.1-07 [Low] audio_bridge_thread 暂停检查点/BREAK 处理与迟到 token 仍依赖实现补充

- **证据**：`redesign-v4.1.md:16-24`（wake_waiters 同时唤醒 legacy cond 与 dataplane control；B 在 WAIT_CONTROL_READY 暂停；FAST_ENTER/RESUME_LEGACY 修正）；`src/include/switch_utils.h:1082`（`SWITCH_READ_ACCEPTABLE` 包含 `SWITCH_STATUS_BREAK`）；`src/switch_ivr_bridge.c:799-815`（`audio_bridge_thread` 在 read 返回 BREAK 后继续循环并在非 BREAK 时写对端）；`src/switch_core_io.c:212-224`（仅 SUCCESS 走代理 fast pass）。
- **触发与影响**：v4.1 冻结了控制唤醒文案，但未明确 `audio_bridge_thread` 在每轮 top 检查 `media_plane_state`/token 并在收到 control wake（read 返回 BREAK）后不重新调用 legacy read/write、不误入 bridge end/BREAK 分支，也未明确失败回滚/迟到 PAUSE_ACK/RESUME_LEGACY 的 token/generation 幂等规则；若实现者仅依赖 wake hook 而不改 bridge loop，BREAK 会被视为可接受继续循环，导致 B 在收到 FAST_ENTER 或 RESUME_LEGACY 前重新调用 legacy read/write，破坏暂停握手。
- **具体修复建议**：在 handoff 契约中明确 audio_bridge_thread 暂停检查点（调用 read/write 前检查 state/token，WAIT_CONTROL 下 BREAK 仅作为唤醒并进入控制等待而非 bridge 结束/继续 legacy），规定迟到 PAUSE_ACK/RESUME_LEGACY 按 token/generation 丢弃或幂等处理，并补双端暂停/超时/回滚/迟到消息测试。

### v4.1 复核 Verdict

**ACCEPT WITH CHANGES**

v4.1 已实质关闭 V4-01、V4-04、V4-09、V4-12，并使 V4-03/V4-05/V4-06/V4-07/V4-10/V4-11 大体收敛（RTCP 有意修正/校验差异表、双计数与 lane RTCP tx 事务、seed/exit 快照、10ms heartbeat/时间比较与 hangup 映射、seqlock 全原子与 64-bit role token 均已补齐；Owner 10x 目标保持不变）。进入阶段 1 编码前仍需修复：
- **阻断项**：V4.1-01 [High] AUTOADJ/RTCP_AUTOADJ 确认路径（RTCP-off/同址确认/窗口确认标志仍会卡死 wait 或误判永久 legacy）；
- **阻断项**：V4.1-02 [Medium] RTP 偏离矩阵中 legacy proxy 对 5..11B 短包/version!=2 的行为描述错误，会污染差分 oracle 期望；
- **阻断项**：V4.1-03 [Medium] `media_timeout` deadline 重排边界公式与 `last_media==0` 哨兵需与 legacy floor/`>` 语义精确对齐，避免零延迟自旋/语义漂移。
其余 V4.1-04..07 为 LOW 收敛项，建议在阶段 1 实现/门禁文档中同步冻结。

## 第四轮复核（v4.2）

复核对象：`docs/review/media-dataplane/redesign-v4.2.md`（2026-12-15，`v4.2 > v4.1 > v4`，基线 `831329c032`）。仅核查 V4.1-01..07 及 HIGH/MEDIUM 阻断项是否闭合、是否引入新 HIGH/MEDIUM 协议矛盾；只读复核，未修改其他文件。Owner 10x 口径（不放宽、不降档，Linux 2000/5000 calls 固定目标）在 v4.2 前言/§5/§6 保持。

### V4.1-01..07 关闭状态（v4.2）

| 编号 | 状态 | 复核结论 |
|---|---|---|
| V4.1-01 AUTOADJ/RTCP_AUTOADJ 确认路径 | **关闭** | v4.2 §1（`:30-49`）增加 legacy `auto_adj_confirmed` 显式确认状态，覆盖同址无 NAT、异址达阈值且 `set_remote_address` 成功两条合法确认分支；窗口自然过期只清标志不置 confirmed；RTCP 关闭时忽略 `RTCP_AUTOADJ`，RTCP 开启时以 `auto_adj_confirmed && !AUTOADJ && (!RTCP_AUTOADJ || (rtcp_remote_addr != NULL && !rtcp_auto_adj_used))` 判定，不再因未收首包 RTCP 而卡死等待，也不误判同址正常呼叫，并补全对应正负测试。 |
| V4.1-02 RTP 偏离矩阵 | **关闭** | v4.2 §2（`:64-80`）已按真实 legacy proxy 行为修正：`<5B` skip、`5..11B` zerocopy 清 packet 返回 BREAK 不转发、`version!=2` `has_rtp=0` 清零丢弃不转发；仅 CC/X/P、未知 PT、payload len≠20ms（≥12B）原样转发；fast 全部丢弃计数，`bad_pt`/`bad_frame_len` 每 leg 100ms 滑动窗口 3 包触发 `DOWNGRADE_REQUIRED`，明确覆盖 v4 立即降级条款；差分 oracle 按类型分别断言 legacy/fast 行为。与 `switch_rtp.c:7305-7310,9024-9042,9366-9396`、`switch_core_media.c:2882-2884,10076-10084` 一致。 |
| V4.1-03 media_timeout 公式/哨兵 | **关闭** | v4.2 §2（`:53-62`）冻结 `last_media_zero` seed、`last_activity_valid=false` 不触发超时、首个合法 RTP/RTCP 或 `reset_media_timer` 置 valid、退出回交 invalid 恢复 `last_media=0`；deadline = `last_activity_ns + (media_timeout+1)*1000000`，整数毫秒 floor + `>` 与 legacy `check_timeout` 一致，未触发按 `activity_query` 最新值重排且 `<= now` 取 `now+1ms` 防零延迟自旋；覆盖边界/并发/哨兵测试。 |
| V4.1-04 RTCP 发送失败/周期/关键命令保留区 | **关闭** | v4.2 §3（`:100-112`）冻结复刻 legacy 预发送推进：生成 report 时更新 `cum_lost/rtcp_rtp_count/last_rpt_*/period_pkt_count`，发送前 `rtcp_last_sent=now`、`rtcp_sent_packets++`、SR `rtp_since_last_report=0` 无论成败均执行；失败只不计成功包/字节并计 `rtcp_tx_drops`；前 4 次 4000ms cadence/比较符按 legacy；`send_rr`/force RR 作为 `rtcp_generate_tx` 参数；成功累计 `sr_packet_count_total/sr_octet_count_total` 供 SR pc/oc。§4（`:145-150`）关键环 128 槽保留区包含 `rtcp_generate_tx` 16 与 `activity_query` 8（合计 96 + spare 32）。 |
| V4.1-05 RTCP 事件合并/ring 语义 | **关闭** | v4.2 §3（`:85-99`）显式冻结 fast 为每个 fresh SR/RR datagram 产生一个 FIFO 事件（明确声明相对 legacy 单 bool 合并的可观察差异并写入 allowed difference/oracle）；同 datagram 复合包按 wire 顺序解析、`rtcp_frame` 持久字段/EMA/截断按 legacy；SDES/BYE/APP/FB-only 不产生事件；ring 容量配置 1..8 默认 4、动态分配、lane head/session tail、满则 drop + `DOWNGRADE_REQUIRED`、quiesce 非阻塞 ack、remove 延迟释放至 drain/quarantine，内存预算计入 lane。 |
| V4.1-06 统计字段/do_mos/error_log | **关闭** | v4.2 §3（`:106-122`）给出 inbound/outbound 更新表（完整 datagram 字节口径、raw_bytes 含 12B 头、成功/失败/丢弃归属、SR oc 公式、RTCP 不入 RTP inbound）、`do_mos` 仅对快照副本计算不回写共享 stats（显式 allowed difference）、error_log 固定 ring 8 项按 start 升序快照/截断 dropped 计数/链表前缀 golden 规则。 |
| V4.1-07 handoff 暂停/BREAK/迟到 token | **关闭** | v4.2 §1（`:7-29`）统一 `flag_mutex` + 原子 `plane_state/generation` 线性化所有 legacy socket 入口（WAIT/LANE/QUARANTINE 下不 ping/close/写 socket）；`audio_bridge_thread` 每次 read/write 前检查 state/token，WAIT_CONTROL 下 BREAK/control wake 不继续 legacy read/write 也不误判 bridge end；token 带 pair/generation/phase，迟到消息丢弃计 `stale_control_msgs` 或幂等忽略。 |

### 是否引入新 HIGH/MEDIUM

**未发现新的 HIGH/MEDIUM 协议阻断项。** 补充几条非阻断（LOW）观察，供阶段 1 实现文档同步：

- **LOW**：AUTOADJ 同址/异址确认分支需在 legacy `rtp_common_read` 中真正落 `auto_adj_confirmed`，并确认 `set_remote_address` 返回值后才置位；另外当 RTP NAT 改址而 `rtcp_auto_adj_used==0` 时 v4.2 允许直接进入 fast，legacy 之后本可通过 `RTCP_AUTOADJ` 调整的 RTCP 源会被 fast 精确源校验丢弃（已属 V4-04 声明的安全差异，建议在 allowed difference/oracle 中加一条 NAT RTCP 源用例）。
- **LOW**：§2 RTP 偏离矩阵建议补充“多异常同时命中时分类优先级”（如 CC/X/P 与未知 PT/帧长同时存在只归入 `bad_ccxp`，不重复计入 `bad_pt`/`bad_frame_len` 滑动窗口），并核对 legacy 5..11B 在 inbound stats 上的实际计数是否需在 oracle 中注明。
- **LOW**：`activity_query` 的 `elapsed_ms` 应明确使用 lane 响应中的单调时间戳还是 session 收到时刻（两处均为单调时钟时差异为调度延迟，不影响 `>` 判定边界但需冻结 oracle 期望）；`switch_rtp_set_max_missed_packets` 各调用点（`switch_core_media.c:2793` 派生、`:2948,9015` 显式 `rtp_timeout_sec`、`:6551,6626,12780,12793` hold/unhold）需按 v4.1 §2 的 `max_missed_explicit` 来源区分显式标记。

### v4.2 复核 Verdict

**ACCEPT**

V4.1-01..07 的协议 HIGH/MEDIUM 阻断项均已关闭，v4.2 在 AUTOADJ 确认状态、RTP 偏离矩阵、`media_timeout` 边界公式与 `last_media==0` 哨兵、RTCP 事务/事件/统计及 handoff 暂停语义上形成了唯一可执行契约；未引入新的 HIGH/MEDIUM 协议矛盾。阶段 1 可按 v4.2 进入 harness/oracle 与 lane 实现，Owner 10x 口径保持不变。
