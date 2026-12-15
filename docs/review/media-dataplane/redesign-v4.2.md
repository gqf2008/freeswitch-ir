# Redesign v4.2：v4.1 复核残余阻断项收敛补丁

状态：按第四轮复核（v4.1）5 位专家残余阻断项收敛；**v4.2 > v4.1 > v4 > v3 > v2**。
Owner 口径不变：**10x 不放宽、不降档；Linux 2000/5000 calls 生产档 10x 为固定目标**。
本补丁覆盖冲突条款；未改核心实现，未 commit/push。

## 1. 控制唤醒/所有权线性化（A4.1-01、S4.1-02、V4.1-07）

- `media_plane_state` 迁移与 legacy socket 操作统一由 `rtp_session->flag_mutex` +
  `_Atomic uint32_t plane_state/generation` 线性化：handoff 在双方 session 已暂停且
  持 `flag_mutex` 时由 `SESSION_OWNED→WAIT_CONTROL`，lane ack 后转 `LANE_OWNED`；
  反向 quiesce ack 后持 `flag_mutex` 转回 `SESSION_OWNED`。所有 legacy 入口
  （`switch_rtp_break`、`switch_rtp_kill_socket`、`switch_core_media_kill_socket`、
  `switch_rtp_destroy`、ping_socket 调用点）先取 `flag_mutex` 再检查 state：
  - `SESSION_OWNED`：原 legacy 行为；
  - 其它状态（WAIT_CONTROL/LANE_OWNED/QUARANTINED）：**不 ping_socket、不
    shutdown/close fd、不写 socket、不置 rtp flags**；只置 `media_plane_wake_t`
    的 `WAKE_KILL/WAKE_BREAK` bit + 写 wake_fd。`kill_socket`/`destroy` 的 socket
    shutdown/close 延迟到 quiesce/remove ack 后由 session 以 `SESSION_OWNED` 执行；
    lane fault 时永远不关闭，转 quarantine registry 回收（R3-02）。
  这样 `switch_channel_perform_hangup()` 的 `SIG_KILL→kill_socket` 不会触碰 lane
  fd；`switch_rtp_break` 不获取 `flag_mutex` 后写 flag 的竞态通过上述锁消除。
- `audio_bridge_thread` 修订点（V4.1-07）：每次 read/write 调用前检查
  `media_plane_state/token`；在 `WAIT_CONTROL` 下收到 `SWITCH_STATUS_BREAK`/control
  wake 时不得继续 legacy read/write，也不得误判 bridge end；只进入控制等待直到
  `FAST_ENTER(token)` 或 `RESUME_LEGACY(token)`。所有 token 带 pair token +
  generation + phase；迟到/旧 generation 的 PAUSE_ACK/FAST_ENTER/RESUME 丢弃并计
  `stale_control_msgs`（或幂等忽略），不得改变当前状态。双端暂停/超时/回滚/迟到
  消息用例纳入测试。
- A4.1-02/V4.1-01 AUTOADJ 确认状态机：
  - 在 legacy `switch_rtp`（rtp_common_read 的 AUTOADJ 段）增加显式字段
    `auto_adj_confirmed`（初始 false，legacy 清理时重置）；仅在以下合法确认分支
    置 true：①`switch_cmp_addr(rtp_from_addr, remote_addr)` 同址匹配并清除
    `AUTOADJ`（含普通无 NAT 呼叫，`auto_adj_used` 保持 0 也可确认）；②异址达到
    `autoadj_tally` 阈值且 `set_remote_address` 成功并清 `AUTOADJ`。窗口
    `autoadj_window` 自然归零只清标志，不置 confirmed；该路径/`RTP_BUG_ALWAYS_AUTO_ADJUST`
    保持/重设 AUTOADJ → `LEGACY_PERMANENT`。
  - `RTCP_AUTOADJ`：仅在 `ENABLE_RTCP` 时适用于 eligibility 等待；RTCP 关闭时
    忽略该标志（不阻塞进入）。RTCP 开启时条件为：`auto_adj_confirmed &&
    !AUTOADJ && (!RTCP_AUTOADJ || (rtcp_remote_addr != NULL &&
    !rtcp_auto_adj_used))`；RTP 源确认且 `rtcp_remote_addr` 已由 SDP/seed 锁定
    即可满足等待（不要求先收到 RTCP）；若 `rtcp_auto_adj_used` 仍为 1（legacy
    已调整 RTCP 源）才等 RTCP 确认清 `RTCP_AUTOADJ`，窗口过期仍置位则
    `LEGACY_PERMANENT`。seed 快照带 `rtcp_remote_addr` 锁定值，fast 仍按 §4 精确
    校验 RTCP 源（不匹配丢弃，有意安全差异）。
  - 测试：RTCP-off/RTCP-on、同址无 NAT、异址 NAT、窗口过期未确认、无 RTCP 包、
    `RTP_BUG_ALWAYS_AUTO_ADJUST` 正/负向。

## 2. 超时 deadline/哨兵与 RTP 偏离矩阵（V4.1-02/03）

- `last_media==0` 哨兵：seed 携带 `last_media_zero`；为零时 fast 设
  `last_activity_valid=false`，`media_timeout` 不触发（对齐 legacy 跳过
  check_timeout），首个合法 RTP/RTCP 或 `reset_media_timer` 才置 valid=true 并设
  `last_activity_ns`；退出回交若 invalid 则恢复 `rtp_session->last_media=0`。
- 精确定时公式：令 `last_activity_ns` 为最近合法活动单调 ns；到期读取
  `activity_query`（见 §4）返回当前 `(gen, valid, last_activity_ns)`；判定严格按
  legacy 整数毫秒 floor + `>`：
  `elapsed_ms = (now_mono_ns - last_activity_ns) / 1000000`，
  `if (valid && elapsed_ms > media_timeout)` 才挂机；等价 deadline =
  `last_activity_ns + (media_timeout + 1)*1000000`。到期未触发时以返回的最新值
  重算 deadline，若计算值 <= now 则取 `now + 1ms`（保证不零延迟自旋）；测试覆盖
  `timeout*1e6-1`、`timeout*1e6`、`timeout*1e6+1`、`(timeout+1)*1e6`、
  `activity_query` 并发更新、last_media==0 不超时。
- RTP 偏离矩阵（修正 V4.1-02）：legacy proxy 实际行为（version2/源校验后）：
  - `<5B`：外层 skip/不转发；
  - `5..11B`：`switch_rtp_zerocopy_read_frame()` 清空 packet 返回 BREAK，
    core media 退出，**不转发**；
  - `version!=2`：`has_rtp=0` 在 read_rtp_packet 清零并丢弃，**不转发**；
  - `CC/X/P` 非 0、未知 PT、payload len≠20ms（≥12B）：legacy proxy 跳过检查，
    **原样转发**（头原样，仅输出 SSRC/seq 改写）；
  - fast：全部丢弃计数（short/bad_version/bad_ccxp/bad_pt/bad_frame_len）；
    `bad_pt` 与 `bad_frame_len` 均为每 leg **100ms 滑动窗口（时间戳单调时钟，
    按到达顺序）内累计 3 个**合法 RTP 头（version2/源锁定/长度≥12）异常包 → 置
    可靠 `DOWNGRADE_REQUIRED` bit（reason 区分）→ coordinator quiesce →
    `LEGACY_PERMANENT`；单/双包只丢弃计数；该规则覆盖 v4 的 payload 立即降级条款。
    同批 recvmmsg 剩余包按 quiesce 丢弃不耗 seq；socket 残余归 legacy。差分 oracle
    对每类分别断言 legacy 实际行为（转发或丢弃）与 fast 规定行为，不要求畸形流
    逐包相等。

## 3. RTCP 事件/事务/统计最终冻结（V4.1-04/05/06、S4.1-06）

- RTCP fresh 事件语义（明确唯一期望）：fast 为每个 fresh SR/RR datagram 产生一个
  FIFO 事件（不再跨 poll 合并；这是相对 legacy 单 bool 合并的**显式可观察差异**，
  写入 allowed difference 与 oracle：FIFO 序列逐字段校验）；同一 datagram 内复合
  包按 wire 顺序解析，SR/RR 按 legacy 解析器更新 `rtcp_frame` 持久字段（RR 保留
  上次 SR 的 ssrc/ntp 等、loss_avg EMA、rtt_avg、report_count/MAX_REPORT_BLOCKS
  截断）；SDES/BYE/APP/FB-only 不产生事件。每 leg 固定嵌入式 ring 容量配置 1..8
  （默认 4；`rtcp_ring[cap]` 动态在 leg 分配时定长，非硬编码 4），项大小
  2048B+family sockaddr+parsed struct；lane 写 `head`（release），session 读
  `tail` 后写 `tail`（release）；满则 drop 计数 + `DOWNGRADE_REQUIRED`。内存预算
  每 leg `cap * sizeof(rtcp_event_t)`，默认 ~9KB/leg，计入 lane 预算；pair_add 预留，
  remove 且 ring 排空/丢弃后释放；pair_add 失败立即 release 预分配的 wake ref/
  ring。quiesce 不等待 session drain（非阻塞 ack），remove 完成后 session 仍可
  读取 ring 中待处理事件（leg 内存延迟释放到 session drain/remove ack 或
  quarantine 回收），若 session 已销毁则丢弃并计数。
- RTCP 发送事务失败/周期语义（冻结为复刻 legacy 预发送推进，避免 oracle 歧义）：
  生成 SR/RR 时在 lane 线程内按 legacy 顺序更新 `cum_lost/rtcp_rtp_count/
  last_rpt_*/period_pkt_count` 等，发送前 `rtcp_last_sent=now`、
  `rtcp_sent_packets++`、SR 分支 `rtp_since_last_report=0` 均执行（不论 sendto
  成败）；sendto 失败仅不计成功发送包/字节统计并计 `rtcp_tx_drops`/日志；前 4 次
  4000ms cadence 与之后 `rtcp_interval` 比较符按 legacy 逐行复刻；`send_rr`/
  force RR 作为 `rtcp_generate_tx` 参数传入。成功发送统计
  `sr_packet_count_total/sr_octet_count_total` 仅成功时累加，SR 的 pc/oc 用累计
  值（legacy `outbound.packet_count`/`raw_bytes - packet_count*12` 口径）。
- 统计字段更新表（V4.1-06）：
  - inbound：每个通过源校验的合法 RTP datagram（含失败/未知 PT/帧长不符？分类明确：
    legacy proxy 对转发前读到的包更新 inbound stats 在 `read_rtp_packet` 内，含完整
    datagram 字节；fast 对**接受并参与转发的有效 RTP** 与 legacy 一样按完整
    datagram 字节记 `raw_bytes/media_bytes/media_packet_count/packet_count`，
    `raw_bytes` 包含 12B RTP 头；discard 的 short/version/CC-X-P/source/bad_pt/
    bad_frame_len 只计各自 drop counter，不计入 inbound 成功 stats（列出有意差异：
    legacy 对 CC-X-P/未知PT/帧长不符会更新 inbound 并转发，fast 丢弃不更新）；
    input SSRC 变化正常计入 inbound；RTCP 不进 RTP inbound stats。
  - outbound：仅成功 sendto 后按完整包字节累加 `raw_bytes/media_bytes/media_packet_count/
    packet_count`（与 legacy proxy write 成功路径一致）；sendto 失败/丢弃不加，
    seq 已消费（§3）；SR oc = 成功发送累计 raw_bytes - success_packet_count*12。
  - `do_mos`：只在 session 拿到快照副本后计算并返回调用者，不回写 lane/session
    stats（相对 legacy get_stats 修改共享 error_log/flaws 的显式差异，记录 oracle
    allowed difference；纯函数 golden 对照用只读副本）。
  - error_log：lane 固定 ring 容量 8，保存最近 8 个 error_period，按 start 升序
    拷贝到快照；超出丢弃最旧并计 `error_log_dropped`；golden 对照规则：legacy
    链表前缀/顺序逐字段对比，截断时比较最近 8 项并记录 dropped 计数；stop/flaws/
    consecutive_flaws 语义与 legacy 相同。

## 4. 并发、邮箱、handle 生命周期与唤醒（IO4.1-01..08、S4.1-01..07）

- **MPSC 邮箱（标准 Vyukov，修正 IO4.1-01/S4.1-01）**：
  - 每槽 `_Atomic uint32_t seq`，初始 `seq[i]=i`；`_Atomic uint32_t enqueue_pos,
    dequeue_pos`。
  - producer：构造固定大小命令；`pos = load(enqueue_pos, relaxed)`；若
    `pos - load(dequeue_pos, acquire) >= capacity` 返回 BUSY；检查
    `slot[pos%cap].seq.load(acquire) == pos`（不满足说明满/竞争，重读或返回
    BUSY，不自旋阻塞）；`CAS(enqueue_pos, pos, pos+1, acq_rel)` 成功者拥有槽；
    写 payload；`seq.store(pos+1, release)`。CAS 保证多生产者不会回退 head/
    重复 ticket。
  - consumer：`pos=load(dequeue_pos, relaxed)`；若 `seq[pos%cap].load(acquire)
    != pos+1` 无可取；读 payload；`seq.store(pos+capacity, release)`；
    `dequeue_pos.store(pos+1, release)`。32-bit ticket 回绕时利用无符号差值，
    槽在消费者回收前不复用；满/回绕测试。
  - 关键环容量默认 **128**（范围 64..256，修正版本矛盾），保留区静态断言：
    quiesce/remove 24 + pair_add 16 + rtcp_generate_tx 16 + activity_query 8 +
    tx_ctl/reset_activity 32 = 96，spare 32；各类型入队检查自有保留计数，满返回
    BUSY 由调用方按 §4（v4.1）策略处理；普通环 256。
- **completion 状态机（IO4.1-02）**：`_Atomic uint32_t state`：
  INIT→ENQUEUED→RUNNING→DONE/FAILED；取消只允许 `ENQUEUED→CANCELLED` CAS 成功
  且 lane 未转 RUNNING，成功则 lane 不会执行；lane 执行副作用前 CAS
  `ENQUEUED→RUNNING`，失败表示已取消直接回滚并 release；进入 RUNNING 后 producer
  timeout/cancel 失败，不得假定无副作用：转 `WAIT_RECLAIM`（禁止 close/free/复用），
  等 completion DONE/心跳/lane fault 处理；lane 完成 CAS RUNNING→DONE、store result
  release、wake，release 引用；producer ref 在 DONE/CANCELLED/孤儿回收释放；refcount 0
  free；迟到 ack 按 generation/seq 丢弃。
- **activity_query 替代直接读原子（IO4.1-04）**：session 不在 lane-owned leg 上
  直接解引用 `last_activity_ns`；`media_timeout` 到期发 `activity_query` 关键命令
  （保留 8 槽），lane 在当前命令边界返回 `(slot,generation,valid,last_activity_ns)`
  completion；无 slot 复用 UAF/ABA；若 lane fault/超时且 heartbeat 不新鲜按 fault
  策略，heartbeat 新鲜则重试/退避，不误挂机。
- **handle/registry 生命周期（S4.1-03）**：把 registry（lane 元数据/slot 表）
  与 data pool 分离；registry 本身全局 refcounted 且不随 drain 释放（仅进程退出/
  refcount 0）；每个 session 持 handle ref（registry + lane 索引），session 生命周期
  内有效至显式 release；drain 置 lane state STOPPED、停止/join lane、等待命令
  completion 结算后释放 data pool；**不等待 session handle 归零**；之后 handle API
  仅访问 registry 读 state 返回 `LANE_STOPPED`，不触碰已释放 pool；handle release
  在 session destroy/leg 完全移除后执行。补 drain 期间/之后并发 API 的 ASAN/UAF
  测试。
- **seqlock/wake 精确序（IO4.1-05/06、S4.1-06）**：seqlock 全部字段 `_Atomic`；
  写者 ver 奇数（acq_rel）→ 字段 store relaxed → ver 偶数（release）；读者
  `v1=load(acquire)`，若奇重试，读字段 relaxed，`atomic_thread_fence(acquire)`，
  `v2=load(relaxed)`，v2==v1 才返回，否则重试（不返回半更新；`SWITCH_STATUS_RETRY`
  可返回控制层）。wake pipe 伪代码冻结：producer 先写 payload/bit，fetch_or
  pending_bits release，write wake_fd（pipe 写 1 字节，非阻塞；满时 EAGAIN 说明
  已有 pending 通知在途，bit 仍持久）；consumer：非阻塞 read 清空 pipe 字节/EAGAIN
  忽略 → exchange pending_bits 0 acq_rel 取 bits → 处理队列/deadline/fault →
  再次 load pending_bits 或检查队列，若空则 poll(wake_fd, deadline) 阻塞；
  write 与 exchange 竞态由“exchange 后再次检查并可能被新 write 唤醒”保证无丢失。
  唤醒对象 `media_plane_wake_t` refcount = session 1 + lane/pair 1；pair_add 失败
  立即 release 临时引用/ring 预留；pair remove/quarantine 回收 release lane 引用；
  最后 ref 关闭 eventfd/pipe/free；测试 stale fd 复用/session 先毁。
- **coordinator lease fencing（S4.1-04）**：`coordinator_tick_ms` 默认 **50ms**
  （范围 10..500），TTL = `max(3*control_timeout_ms, 2*coordinator_tick_ms +
  control_timeout_ms)`（默认 max(150,150)=150ms）；A 在 control wait 的 tick/
  每次状态迁移刷新 `_Atomic coordinator_epoch`（值+1 或时间戳+seq）；B 接管时用
  CAS 递增 epoch 获得 fencing token，后续所有 quiesce/remove 命令携带 epoch；
  lane 校验 epoch 单调（拒绝旧 epoch 命令）；租约未过期且 A 无响应时 B 先转
  `WAIT_RECLAIM`，lease 过期后才 CAS 接管；测试慢时钟/抢占/双挂机/旧 epoch 命令。
- **配置表补充（IO4.1-05）**：统一表增加 `rtp-dataplane-max-fds-per-lane=2048`、
  `rtp-dataplane-key-ring=128`、`rtp-dataplane-control-check-packets=64`、
  `rtp-dataplane-coordinator-tick-ms=50`、`rtp-dataplane-heartbeat-ms=10`；
  “条件 burst”表述改为阶段 1 **无自动 burst**，仅 `batch=1` 默认或显式 >1
  Linux recvmmsg；payload/seq 等字段定义一致。
- **API 白名单（S4.1-07）**：FAST_RELAY allowed：`switch_channel_*` 控制/flag 查询、
  `switch_core_session_queue_message/signal_state_change/kill_channel/wake_waiters`、
  `switch_core_session_get_uuid/name`、读 stats via `switch_rtp_get_stats` 快照副本、
  coordinator/control APIs、deadline/wake、RTCP transaction 提交 API；
  prohibited/redirected：`switch_rtp_read/write_frame`、`switch_rtp_break`（重定向）、
  `switch_rtp_kill_socket`/`switch_core_media_kill_socket`（延迟到 SESSION_OWNED）、
  `switch_rtp_destroy`（先 quiesce）、`switch_rtp_set_remote_address/ping/
  check_rtcp_and_ice/set/clear_flags/set_telephony_event/set_cng_pt`（经 coordinator/
  降级）、直接 `sock_input/sock_output/rtcp_sock_*` 访问；实现私有头冻结完整
  符号表并 grep/静态检查 + TSAN 负向用例。

## 5. 有效 run / oracle / 证据门禁精确化（B4.1-01..06、IO4.1-05..08）

- **有效 run 公式冻结**：nCPU=online CPUs；`loadavg1_start <= max(2.0, 0.25*nCPU)`
  且 `loadavg1_end <= max(2.0, 0.35*nCPU)`（自身 peer worker 负载计入并记录；
  不满足 -> invalid）；目标负载 `target_pps = legs*pps_per_leg`；窗口
  `measure` 去掉首尾各 10ms 边界，计数/延迟只在 `[t0+10ms, t1-10ms]`；`actual_pps
  = peer_tx_in_trimmed_window / trimmed_wall`，要求 `|actual_pps-target|/target
  <= 1%`；主指标分母 `peer_rx_forwarded_valid` = 在窗口内发出且被 peer 收到、
  通过逐包 oracle 校验的转发 RTP 包（按每 leg seq/time 区间匹配，不用含 warmup
  backlog 累计值）；valid 要求 `peer_tx_errors==0`、`loss_ratio =
  |peer_tx_window - peer_rx_valid|/peer_tx_window <= 0.2%`、schema/path/oracle 全
  通过、`lat_clipped==0`（>1s 样本必须为 0 才是有效验收，否则 diagnostic）；
  任一失败 `valid:false` + `invalid_reasons[]`，runner 非零退出。
- **重复/CI/加跑**：主验收档每配置 legacy/new 交错顺序 5 轮（Latin square/
  alternating），报告 median/min/max/IQR/95% CI = mean ± t_{0.975,n-1}*s/√n
  （n≥5；脚本内置 t 表，n=5..9）；若 IQR/median >10%，加跑至 n=9，仍 >10%
  则整组 invalid 换受控主机；阈值/通过判定用 median，10x 通过公式：
  `median_baseline_us_per_peer_forwarded_pkt / median_new_us_... >= 10.0` 且双方
  valid、同配置、同分母，不得挑口径；CI 与全样本落盘。
- **oracle 门禁**：`oracle.ok` 字段枚举明确包含 `ts_jumps`（mode-aware：阶段 1
  proxy/fast 必须 0；normal ticking 仅参考不计入阶段 1 通过，其允许范围须在阶段 2
  前 trace 归因冻结），`bad_version/bad_pt(白名单参数化)/bad_len/bad_frame_len/
  bad_ccxp/source/short/oversize/seq_gaps/ssrc_changes/payload_mismatch/
  marker_mismatch/seq_map/ts_map/ssrc_map/pt_map/duplicate/out_of_order`；negative/
  注入用例按预期 allowed 字段逐项列期望（不允许 blanket ignore）。Runner 退出码
  显式绑定：0 仅当 schema 校验通过 && valid=true && path_proof.ok && oracle.ok
  && pps偏差≤1% && loss≤0.2% && peer_tx_errors==0 && lat_clipped==0 &&
  binary/lib sha256 与配置 hash 匹配；否则不同非零码并保留失败证据；§7 重申
  v4 §8.3 差分 oracle 与 negative 矩阵（sendto EAGAIN/ENOBUFS/硬错误、畸形/
  CC/X/P/未知PT/帧长、RTCP 伪造源/version0/队列溢出、negative eligibility、
  pair 并发挂机、slot/role/generation wrap、lane fault/quarantine、长 churn/soak）。
- **Stage1 floor/harness 模型要求**：production-like floor 必须包含源地址/端口/
  family 校验、RTP version/CC/X/P/PT/帧长校验、固定包池/路由/控制命令/deadline/
  RTCP fd 与快照、跨腿 alias fd 发送拓扑（leg i 的 fd 发往 partner peer；不跨 fd
  sendmmsg）、warmup drain/seq 窗口边界、rx 错误/drop/EAGAIN 计数、valid_run/
  lat_clipped；矩阵 1000/4000/10000 sockets × lanes 1/2/4/8 × batch 1/显式16
  × RTCP-off/on × epoll/kqueue 以及 busy-poll 与 io_uring multishot/AF_XDP 原型；
  输出精确 p50/p99/p999（或明确 HDR 误差）、syscall 分类、批大小直方图、lane
  负载、per-leg RSS、schema v1 文件/校验器、构建身份（commit/binary/lib/CFLAGS/
  config/harness sha256）；历史单次/lossy 数据标 `preliminary:true,
  acceptance:false`。
- **工具/报告立即修正**：`lane_floor.c` 标 simplified reference；修 tx 成功/失败
  计数、输出 tx_errors、sendmmsg partial 逐条计数、测量边界快照（events/polls/
  rmm/bgt 与 tx/rx 同窗口）、`lat_clipped_over_1s` 与 `p50_lower_bound_bucket_us`
  字段名/报告“≥”标注；旧 JSONL 重跑或标 legacy；两份 Stage0 报告清理重复标题、
  “24 次有效”、不可达/不可承诺历史章节标注“Owner 决策前观察，已被 v4/v4.1/v4.2
  §7/§8 取代”、删除不可追溯行、proxy 命名统一、`preliminary/acceptance:false`
  标记；文档引用修正（v4.1 §7、B4-01/05/06 标签、标题范围包含 B4-09）。
- JSON schema v1 冻结文件：`tools/media-plane-bench/schema/stage1-run.schema.json`
  与校验器（Stage1 harness 落地时同步提交），必填字段如前述；per-leg RSS、
  精确 p50/p99/p999、syscall 分类（recv/send/epoll/kevent/io_uring）、harness/
  binary/lib sha256、CFLAGS/config snapshot、loadavg start/end、valid/reasons。

## 6. 执行顺序

1. 本 v4.2 快速复核确认无 HIGH/MEDIUM 阻断后，立即进入阶段 1 代码：
   先落 Stage1 harness/oracle/schema/runner 门禁与 lane_floor 修正，
   再实现 `src/switch_media_plane.c`/`switch_media_leg.c`/私有头与集成钩子
   （token role/slot、全原子 seqlock、Vyukov MPSC+completion、wake_t/ring、
   handoff/bug/seed、eligibility/AUTOADJ/media_timeout、RTP relay/RTCP tx、
   quarantine/drain/registry/API 重定向），按 ASAN/UBSAN/TSAN/fuzz 门禁。
2. 用真实 zero-copy lane 跑 2000/5000 calls 生产档与 production-like floor，
   围绕 10x 差距持续优化（批量/结构复用、busy-poll、io_uring multishot、AF_XDP
   原型），不降档、不改口径、不 push，按 5 分钟节奏报里程碑。
