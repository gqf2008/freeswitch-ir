# FreeSWITCH 事件循环媒体数据面 Redesign v3（第二轮评审收敛稿）

状态：按第一轮 + 第二轮独立专家组意见收敛；待聚焦复审。未实现核心媒体代码。
日期：2026-12-15。基线：831329c032。Stage 0 实测见 `stage0-report.md` 与 `stage0-data/`。
本文件是对 `redesign.md` v2 的契约收敛版；冲突处以本文件为准。

## 1. 首期（阶段 1）范围与唯一决策

- **首期 fast relay 只覆盖 `CF_PROXY_MEDIA` 同 codec relay（PCMU/PCMA 之一）**。
  普通 non-proxy bridge 首期固定走 legacy（不能以“proxy_media 语义”去替代普通 bridge）；
  普通 bridge 的 ticking/no-tick 是 Stage 0 基线与后续阶段候选，不进入首期 FAST_RELAY。
- 参考模型**唯一冻结为现有 proxy_media 路径的可观测行为**（oracle 直接对比真实
  proxy_media legacy）：不改 timestamp、不改 marker、不改 PT；只做输出 SSRC 与 seq
  映射（见 §2）。不做转码/jitter buffer/PLC/主机媒体恢复。
- 首期支持**独立 RTCP socket（非 RTCP-MUX）**：lane 负责 poll RTCP fd，将收到的 RTCP
  交给会话线程；会话线程按定时器生成 SR/RR，通过关键 `tx_ctl` 命令由 lane 发送；
  lane 维护入向 RR 所需原始统计与 SR 快照（§4）。RTCP-MUX/RTCP passthru/
  `fire_rtcp_events`/AVPF 首期排除走 legacy。
- DTMF/CN：首期 eligibility **强制排除** 任何 `te/recv_te`（telephone-event 协商）、
  `cng_pt/AUTO_CNG`、带内 DTMF、DTMF 注入/回调/`bridge_filter_dtmf` 需求；这些通道
  legacy。阶段 2 再实现 lane 单写者 RFC2833/CN 协议并经独立评审。
- 首期仅支持：IPv4/IPv6 同族本地-远端（`sock_input == sock_output` 别名 fd；
  混合地址族/独立 RTP 输出 fd 的流均 legacy）；answered 且 bridge 已建立（answer
  timeout/lead frames/media ack 已完成）后才允许进入 FAST_RELAY。
- 默认 deny：新增独立 `switch_media_plane_eligible()`，返回 route/leg 白名单；任何
  未列条件或运行期变化触发同步降级 legacy。旧 `rtp-pump-*` 与新数据面配置互斥，新面
  启用时要求 `rtp-pump-threads=0`。

## 2. RTP 头改写与单写者契约（冻结）

以真实 `CF_PROXY_MEDIA` legacy 分支（`switch_rtp.c` proxy write path）为唯一 oracle：

| 字段 | 首期 fast relay 规则 |
|---|---|
| version | 必须 2；否则丢弃 + `bad_version` 计数（安全边界，故意不回传畸形包；oracle 的畸形 negative 用例单列） |
| CC/X/P | 仅允许 `CC==0 && X==0 && P==0`；否则丢弃 + 计数（安全边界；不复制 legacy proxy 的畸形透传） |
| PT | 只允许协商的 PCMU/PCMA PT（固定）；任何 PT 变化/未知 PT → quiesce 降级 legacy |
| payload len | 必须等于固定帧长（`8000/pps` 字节，PCMU/PCMA 20ms=160）；否则丢弃计数 |
| SSRC | 输出固定为每方向选定 SSRC；不随输入 SSRC 变化（记录/测试） |
| seq | 输出每方向独立 16-bit 计数器，**按 legacy proxy 行为在发送前递增，sendto 失败不回滚**；丢弃不额外造 gap；具体与 oracle 逐包核对 |
| timestamp | **原样保留输入 timestamp**（proxy legacy 不改 ts）；不做 marker/ts 重算 |
| marker | 原样保留输入 marker |
| 发送失败 | 非阻塞 `sendto(MSG_DONTWAIT)`；`EAGAIN/ENOBUFS/EINTR` 不阻塞、不重试，计 `tx_drops`；seq 按 legacy proxy 预递增语义；不虚增 `tx_packets`/`octet_count`；错误限速日志 |
| 源校验 | 注册时锁定 peer 地址/端口；逐包校验源地址与锁定地址一致（否则丢弃计数），首期不支持地址漂移/AUTOADJ 运行时改址 → 必须 legacy |

- **单一写者**：FAST_RELAY 期间，RTP socket 读写、seq/ts/SSRC、marker、RTP stats、
  RTCP fd poll、RTCP 发送触发仅 lane 写；`switch_rtp_t` 这些字段由 lane 独占更新；
  会话线程不直接写。会话通过版本化快照读；RTCP 生成通过 `tx_ctl` 委托 lane 发送。
- `route_remove` 快照回交字段：输出 SSRC、seq、timestamp 映射状态、`last_write_ts`、
  marker/need_mark、RTP/RTCP stats、`rtcp_last_sent`、DTMF/CN 状态（首期恒空）；
  会话恢复 legacy 前应用快照，避免重复/跳号/SSRC 突变。
- 非法包/负向用例：oracle 把合法流逐包对照 proxy legacy；畸形/CC/X/P/unknown PT 明确
  断言安全丢弃并计数（不是 legacy 透传）；阶段 1 接受此安全差异并在文档冻结。

## 3. Eligibility、AUTOADJ 与运行期降级（冻结）

`switch_media_plane_eligible()` 默认 deny，至少检查（逐项负向测试）：

- `CF_PROXY_MEDIA` 已置位且非 `CF_PROXY_MODE`/bypass；非转码 PCMU/PCMA 白名单同 PT/
  ptime；`cur_payload_map/pt/recv_pt`、`read_impl` 与固定帧长一致；无视频/文本/T38/UDPTL；
- 非 hold/unhold、`CF_HOLD_ON_BRIDGE`、`CF_LEG_HOLDING`、`CF_AUDIO_PAUSE_READ/WRITE`、
  `CF_BRIDGE_NOWRITE`、`CF_SUSPEND`、`CF_ACCEPT_CNG`、early media/未 answered、
  `bridge_pre_execute_app`/`exec_after_bridge`/`transfer_after_bridge`、`bridge_filter_dtmf`、
  `input_callback`/`bridge_generate_comfort_noise`、`bypass_media_after_bridge`、
  `rtp_rewrite_timestamps`/`rtp_pass_codecs_on_reinvite`、`execute_on_media_timeout` 等；
- 无 `session->bugs`/录音/检测/会议/IVR/放音/注入；无 `SSF_MEDIA_BUG_TAP_ONLY`；
- 无 `SWITCH_RTP_FLAG_RTCP_MUX`/RTCP passthru/fire_rtcp_events/AVPF；无 ICE/STUN/DTLS/
  SRTP/`CF_SECURE`；无 `te/recv_te > 0`（telephone-event）、`cng_pt`/AUTO_CNG、带内 DTMF；
- `disable_rtp_auto_adjust` 为真/`SCMF_DISABLE_RTP_AUTOADJ` 已置位，**或**
  `SWITCH_RTP_FLAG_AUTOADJ` 已在收到首包源确认后清除且 peer 地址锁定。若建桥时
  AUTOADJ 仍在，首期不进入 FAST_RELAY；会话在首包确认/标志清除后重新评估一次（可配置
  关闭自动重试）；默认配置不带 `disable_rtp_auto_adjust` 的呼叫不会永久被误拒但需等源确认；
- 无自定义 `rtp_bugs`（包括 automatic bugs）；`sock_input == sock_output` 且同地址族；
  无旧 pump 挂载。

**运行期降级触发**（在每个入口执行同步 quiesce，首包前完成）：

re-INVITE/PT/codec/ptime/地址族/端口变更、hold/pause/mute、transfer/rebridge、hangup、
录音/媒体 bug 增删（`switch_core_media_bug_add/remove` 等 API 钩子）、
`switch_rtp_set_telephony_event/cng_pt`、`switch_rtp_set_remote_address`、DTMF/播放注入、
channel flags/messages/state changes 影响媒体、RTCP 设置变化；任一项失败即整体回退 pair。

## 4. RTCP、统计、超时、挂机（冻结）

- **fd ownership 表**补充：`rtcp_sock_input`、`rtcp_sock_output`、`rtcp_from_addr`、
  `rtcp_frame`、`stats.rtcp`、`rtcp_interval`、`rtcp_last_sent`。首期非 mux RTCP fd
  由 lane poll；收到的 RTCP 送入**独立高优先级有界队列**（容量可配置，溢出计
  `rtcp_event_drops` 并触发该 leg/pair 降级 legacy，不静默丢 SR/RR/BYE）。
- **SR 生成**：会话定时器读 versioned seqlock 快照：`ssrc`（输出）、`last_seq`、
  `last_sent_ts`、成功发送 `packet_count`/`octet_count`（只计实际 `sendto` 成功 payload
  字节）、`last_tx_wall_ns`；快照版本一致后组装 SR；通过可靠 `tx_ctl` 命令交给 lane
  发送（`tx_ctl` 是预留关键命令；不走可溢出事件队列）。RTCP BYE 不做挂机动作（保持
  legacy）。
- **RR 统计**：lane 按原始入向 RTP 头（peer SSRC/seq）与单调到达时间维护
  `extended_max_seq`、`cycles`、`base_seq`、`expected/recv/lost`、fraction、jitter；
  会话从快照读取；算法与 legacy `rtcp_stats` 逐字段对照 oracle（首期以 proxy_media
  legacy 实际行为为准，不另行发明不同口径）。
- **事件队列**：lane→session 分离 RTCP（高优先级、可靠/有界触发降级）、错误/统计（可
  合并/计数丢弃）、DTMF/CN（首期无）；事件带 `(leg slot, generation)` 值拷贝，无 session
  指针；溢出策略显式、限速日志；lane 不阻塞在队列上。
- **last_activity 事件集**：合法 RTP 入包、有效 RTCP 包、RTCP 成功读取重置、按 legacy
  `switch_rtp_reset_media_timer`/`last_media` 规则对齐；非法/源伪造丢弃包不计入。
  会话定时器通过 deadline scheduler 检查 `media_timeout`/`max_missed_packets`（首期
  proxy eligible 不 hold；hold 走 legacy）；定义并测试最大检查延迟；完整挂机原因映射：
  `MEDIA_TIMEOUT`、`max_missed_packets` `-2`、socket error、SRTP error 等与 legacy 对齐。
- **统计快照 schema**：lane 本地更新 `inbound/outbound` 基础计数、字节、丢包、错包、
  `rtcp` 字段、`last_rx/last_tx` 单调纳秒；seqlock 版本发布；`switch_rtp_get_stats()`/
  `do_mos`/CDR 在会话一致快照上计算，禁止并发写 shared stats。
- **无每会话固定 tick**：FAST_RELAY 下不注册 20ms/100ms 周期定时器；会话等待使用
  deadline（下一超时/RTCP/deadline）+ 控制事件唤醒（共享 deadline 调度或每会话
  仅 next-deadline condvar）；空闲 CPU 目标接近 Stage0 notimer/proxy 基线。

## 5. 交接、所有权、并发内存模型（冻结）

- **状态机**：`SESSION_OWNED`（session 读写 socket）→ `LANE_OWNED`（lane 读写）
  只能经 `QUIESCING` 由 session 发控制事务切换；pair 事务由 **A/主 leg 会话控制协调器**
  唯一发起（B 侧 hangup/transfer 经 channel message 请求 A 协调）；A 串行化 pair 的
  route_add/remove/rebuild；失败整体回滚，不存在 half-relay。
- **进入**：完成 answered/bridge 建立和 eligibility 后，session 发 `pair_add`；lane
  在控制命令中接收双方 leg 注册、轮询表、seqlock 快照初始化；ack 后双方进入
  FAST_RELAY，会话进入控制等待。
- **quiesce 出去**：session 发 `pair_quiesce/remove` → lane 停止新 RX 派发、处理当前
  poll 批内已取事件、停止 TX 并发布状态快照（不再等待可被 flood 饿死的条件）；ack
  超时固定（建议 50ms，配置范围 10–200ms）后强制停止：丢弃本批在途包并计
  `quiesce_drops`，仍发布快照并 ack。session 收到 ack 后关闭/替换 fd 或恢复 legacy
  读写；在途被丢弃包可能产生 seq 间隙，记录到统计；下一 legacy 包按快照续接 seq/SSRC。
- **socket 模式/别名**：lane 用 `MSG_DONTWAIT`/`recvfrom`/`sendto(MSG_DONTWAIT)`，
  不改变 session socket 的 blocking/nonblocking 选项；legacy 恢复无需恢复选项。首期
  eligible 要求 `sock_input == sock_output`（同族别名）且 rtcp fd 为独立非别名；混合
  family/别名冲突走 legacy。fd 表、pollset 注册与关闭均先经 lane ack，禁止 session 在
  LANE_OWNED 时 close；fd 复用需要新 generation，旧 generation 事件忽略（fd ABA 测试）。
- **poll 事件 token**：epoll/kqueue udata 只存 **32-bit slot index**（或 token），不存
  `leg*`；lane 用 slot→leg 表，事件处理先校验 slot active + generation 匹配，再解引用；
  slot 在无 pollset 事件/无 in-flight 后才复用；消除 udata 裸指针 UAF/ABA。
- **generation/回收**：32-bit generation（attached per slot）随每次 add/remove 递增；
  `media_leg/route` 由 lane pool 持有，只在 lane 邮箱事务中创建/释放；session handle
  只是 `(lane,slot,generation)`；拆腿 ack 后引用归零才释放；不采用“热路径 RCU 指针”；
  所有跨线程数据只经 mailbox/事件队列/seqlock，值拷贝，不带裸 session/channel 指针；
  lane 绝不获取 session/channel 锁。
- **控制邮箱**：session→lane MPSC，按命令类型有界；**关键命令（pair_add/quiesce/
  tx_ctl/remove）保留专用配额并有独立可靠 completion 队列**（不经过可溢出事件队列），
  session 等待 ack 有超时/cancel；cancel 后迟到 ack 按 generation/sequence 拒绝并清理；
  lane 邮箱满时 session 请求立即失败/走 legacy，不丢关键命令、不死锁。
- **事件队列溢出**：错误/统计低优先级可合并/丢弃并计数；RTCP 队列溢出触发 pair 降级
  legacy 而非静默丢；控制事件不阻塞 lane。
- **日志/故障监督**：lane 日志限速且不引用 session/channel 指针；每 lane 有 heartbeat/
  epoch；控制协调器检测 lane 无响应/错误计数超限 → 标记 leg pair 故障，尝试由 session
  安全 hangup/fallback；配置 reload 只影响新 call（已有 FAST_RELAY 保持到 quiesce 或
  运维显式 drain），统计 reset 使用 epoch 并清空快照。
- **C 专项契约**：所有长度/偏移校验、`size_t` 溢出检查（`bytes + header <= slot cap`）、
  对齐/严格别名避免（memcpy）、无未初始化/Signed overflow/移位 UB、所有错误路径释放、
  可失败分配检查、format string 固定、fd/端口/配置校验、结构体布局显式 padding 与
  cache-line 对齐；ASAN/UBSAN/TSAN + 畸形包 fuzz 门禁。

## 6. Bridge/会话控制等待（冻结）

- 首期 FAST_RELAY 在 answered + bridge 已建立后切换；`audio_bridge_thread` 在
  FAST_RELAY 下不执行每帧 read/write，改为等待：
  1) 控制事件队列（hangup/transfer/re-INVITE/UNBRIDGE/bridge 消息/channel 状态变化/
     private event/kill signal）；2) 下一 deadline 定时器（RTCP/timeout/bridge 结束 timeout）。
  唤醒源统一通过 session channel signal/控制 eventfd/pipe；不依赖 20ms 读帧循环。
- 等价清单（逐项测试）：hangup 原因传播/双方同时挂机、bridge 结束、CDR/统计快照、
  answer timeout（进入 fast 前已过）、lead frames/media ack（进入 fast 前已完成）、
  transfer/rebridge、hold/pause/mute（触发降级）、private event/UNBRIDGE、channel event、
  `execute_on_*` 中与媒体相关项（不 eligible/legacy）。播放/DTMF/会议/IVR 等首期不
  eligible，不要求在 fast 中实现。
- 会话线程在 FAST_RELAY 仅做控制/定时/RTCP/统计/事件；任何媒体写入必须经 lane
  `tx_ctl` 关键命令（仅低频 RTCP，首期不开放媒体注入）。

## 7. 阶段 0 校准结果与验收阈值（据实测修订）

Stage 0 已产出真实数据（详见 `stage0-report.md`）：Apple M4 10-core macOS：
- 500 calls / 1000 legs / 50pps-leg：normal ticking 74.8 µs/rx-pkt（3.73 cores，
  0.373%/leg，idle 4.50 cores）；normal notimer 57.5 µs（2.87 cores，0.288%/leg，
  idle 0.0015 cores）；proxy_media 55.3 µs（2.76 cores，0.276%/leg，idle 0.0016 cores）。
- 同机净循环下界：recv-only 2.69 µs/pkt；recv+sendto relay 6.45 µs/pkt。
- 因此本机 10x 目标：相对 ticking 7.48 µs/rx-pkt（可达上界 ~11.6×，紧）；相对 notimer
  5.75 µs、proxy 5.53 µs（均低于 6.45 µs 物理下界，同机 1000 legs 不可达）。
- 验收建议（待 Owner 确认）：macOS 主验收以 **normal ticking** 为基线 ≥10x；notimer/
  proxy 作为严格对照和物理上界，若要求三者都 ≥10x 需改平台下界/放宽；Linux 用同一
  harness+floor 重测后冻结阈值。5000 legs 在 macOS 因 `maxprocperuid=2666` 旧路径无法实测，
  只能给外推，需 Linux/新数据面验证。
- harness 冻结路径：`tools/media-plane-bench/fs_stage0.c`（真实 core/session/bridge/
  switch_rtp/UDP peer；独立子进程 peer；路径证明 + oracle 字段）、`net_floor.c`、
  `run_stage0.sh`、`conf/freeswitch.xml`。阶段 1 必须用同一 JSON 字段和 100/500 calls
  矩阵复测，并新增 sendto 失败/畸形包/负向 eligibility/并发路由 oracle。

## 8. 阶段与门禁

- 阶段 0（已完成本报告）：production-faithful harness + 路径证明 + oracle 骨架 + 三基线
  + 平台下界 + 10x 校准建议。
- 阶段 1（待 v3 聚焦复审通过 + Owner 确认阈值）：lane 数据面内核（proxy_media-only、
  同族别名 fd、同 lane pair、RTCP 经 tx_ctl、控制/事件/快照/所有权/quiesce 状态机、
  默认 off）、oracle/安全门禁与基准复测；不碰普通 bridge/录音/DTMF/CN/SRTP/ICE。
- 阶段 2：DTMF/CN lane 单写者、普通 bridge（另立 oracle）、更多 eligibility；阶段 3：
  独立异步录音 tap；SRTP/DTLS 按收益/风险另评审。每阶段独立多角色评审 + QA 后提交，
  不 push。
