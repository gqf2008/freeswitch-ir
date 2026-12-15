# Redesign v4.1：第四轮聚焦复审 HIGH/MEDIUM 收敛补丁

状态：按第四轮 5 位专家（A4、V4、S4、IO4、B4）残余项收敛；**v4.1 > v4 > v3 > v2**。
不改 Owner 口径：**10x 验收不放宽、不降档；Linux 2000/5000 calls 生产档 10x 为固定
目标**。本补丁只收敛契约与门禁，不代表核心实现已完成。

## 1. 控制唤醒、FAST 所有权与 coordinator（A4-01/A4-10/V4-10）

- 新增每 `switch_rtp_t`/session 原子态 `media_plane_state`（SESSION_OWNED/
  WAIT_CONTROL/LANE_OWNED/QUARANTINED）。`switch_rtp_break()` 与
  `switch_core_media_break()` 在 `media_plane_state != SESSION_OWNED` 时：
  **不获取 `flag_mutex`、不置 `SWITCH_RTP_FLAG_BREAK`、绝不调用 `ping_socket()`/
  `switch_socket_sendto()`、不写任何 socket**；只调用
  `switch_core_session_wake_dataplane_control(session, WAKE_BREAK)`：对 session 的
  `_Atomic pending_bits` 置位并写 control eventfd/pipe（见 §4）。legacy 路径原样。
- `switch_core_session_queue_message()`、`signal_state_change()`、`wake_session_thread()`、
  `switch_channel_hangup()/set_state()` 统一调用新封装
  `switch_core_session_wake_waiters(session, mask)`：同时唤醒 legacy `session->cond`
  与 dataplane 控制等待（eventfd/pipe + pending_bits），保证同一消息/挂机同时可见；
  唤醒不依赖 lane ack。`switch_rtp_break` 不再有“立即唤醒”与“改道”二义：FAST 下
  唯一含义是无 socket 副作用的 control wake。
- Handoff 文字修正（V4-10）：B 在 `WAIT_CONTROL_READY` 暂停 read/write；在收到
  `FAST_ENTER(token)` 前不得进入 FAST media 路径，但收到 A 的 `RESUME_LEGACY(token)`
  时允许恢复 legacy（失败回滚）；只有 `FAST_RELAY` 且无 quiesce 时才禁止回 legacy。
- A coordinator 选择：A = 持有 `CF_BRIDGE_ORIGINATOR` 的 leg；若双方均无/均有
  originator（rebridge 边界），按 pair token 规则选 UUID 字典序较小者为 A，并在
  pair token 中记录。A 在 `WAIT_CONTROL/FAST_RELAY` 的每次 control wake 与
  `rtp-dataplane-coordinator-tick-ms=100`（默认；范围 10..1000）deadline 刷新
  `_Atomic coordinator_epoch`；lease TTL = `3*control-timeout-ms`（≥150ms），B 通过
  channel/lane 只读检查；A hangup 时同步 `pair_quiesce/remove` 并通知 B；A 线程消失
  且 lease 过期后 B 为 acting coordinator，按 §6.1 幂等移除；lease 未过期时 B 的
  `coord_request` 超时后不自行破坏 pair，转 quarantine/hangup 兜底。双挂机/同时
  request 用 pair token 幂等（第二者收 `ALREADY_QUIESCED/REMOVED`）。

## 2. Eligibility 精确化、media_timeout 与 AUTOADJ（A4-02/A4-04/A4-09/V4-01/V4-02/V4-09）

- **max_missed 来源区分（A4-02/V4-01）**：在 `switch_rtp_t`/Media engine 增加
  `bool max_missed_explicit`（`rtp_timeout_sec` 或用户显式设 max_missed 时置 true；
  `check_media_timeout_params()` 由 `media_timeout` 自动派生时置 false）。Eligibility：
  - 拒绝 `max_missed_explicit == true && max_missed_packets > 0`（用户要走
    max_missed/-2 语义，保持 legacy）；
  - **允许** `media_timeout > 0 && max_missed_explicit == false`（即使自动派生的
    `max_missed_packets > 0`）；fast 只使用 `last_activity_ns + media_timeout` 判定，
    不消费 `max_missed_packets`；
  - `media_timeout == 0 && max_missed_packets > 0` 拒绝（legacy `-2`）。
- **RTCP_AUTOADJ（V4-02）**：AUTOADJ 会同时置 `AUTOADJ` 与 `RTCP_AUTOADJ`；初始
  `LEGACY_BRIDGE_AUTOADJ_WAIT` 允许两者存在；首次确认判定必须是**真实源确认**：
  收到与 SDP 初始 `remote_addr` 不同且经 legacy `set_remote_address` 锁定的合法
  RTP 源，或 `auto_adj_used` 由该确认路径置位；仅当 `AUTOADJ`、`RTCP_AUTOADJ`
  均清除后才做一次 eligibility 复评。窗口自然过期（`autoadj_window` 到 0）/
  `RTP_BUG_ALWAYS_AUTO_ADJUST`/`rtcp_auto_adj_used` 仍置位 → `LEGACY_PERMANENT`
  （负向测试）。
- **精确字段/哨兵（A4-04/V4-09）**：
  - `smh->mparams->te == 0 && recv_te == 0 && cng_pt == 0`，且
    `rtp_session->te == INVALID_PT && recv_te == INVALID_PT && cng_pt == INVALID_PT`
    （新增 `switch_rtp_has_te_cng()` helper 暴露统一判定，不直接引用文件内常量）；
  - `!switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_PASSTHRU)`（不调用 setter
    `switch_core_session_passthru`）；同时只要求 `CF_AUDIO` 置位；
  - 明确音频 only：拒绝 `CF_VIDEO/CF_HAS_TEXT/CF_IMAGE_SDP`、`v_engine->rtp_session`
    或 `t_engine->rtp_session` 非空、`event_hooks.video_read_frame/video_write_frame/
    text_read_frame/text_write_frame` 非空；
  - **pair 双腿均独立判定**：A、B 各自全部条件通过（含 B 腿独有 channel 变量/flags/
    hooks/jb/bugs/RTCP/direction）；任一不满足整个 pair legacy，不能以 A 的
    eligibility 代替 B。
- 其余 A4-04 修正写入实现谓词表：CF_VIDEO/TEXT 排除、mparams te/recv_te/cng_pt、
  RTP flags 使用真实 enum（INVALID_PT 255 不能与 PCMU PT0 混淆）。

## 3. 超时、快照新鲜度与挂机原因（A4-07/S4-04/V4-07）

- lane 为每 leg 维护独立 `_Atomic uint64_t last_activity_ns`，每个合法 RTP/合法 RTCP
  到达时 `atomic_store_explicit(..., relaxed)` 更新（不发布整份 stats 快照，成本可忽略）；
  初始值 = 从 legacy `last_media`（微秒 epoch）换算到启动单调时钟基线：在 pair_add
  种子快照记录 `now_mono_ns - (now_micro - last_media)*1000`（若 last_media==0 则按
  `now_mono_ns` 处理并记录），回交时反向换算回 legacy 微秒。
- `media_timeout` 判定：deadline 到期时 session 直接 acquire 读 `last_activity_ns`
  （或发同步 `activity_query` key 命令取当刻值）；按 legacy 整数毫秒 floor 语义：
  `elapsed_ms = (now_mono_ns - last_activity_ns) / 1000000`；
  `if (elapsed_ms > media_timeout)` 才触发 `execute_on_media_timeout` +
  `SWITCH_CAUSE_MEDIA_TIMEOUT`（与 `check_timeout` 的 `>` 一致，不用 `>=`）。
  若未超时则按最新值重排 deadline。
- **有意改进**：legacy proxy 无 timer 时 5s poll 才检查超时（延迟可达 ~5s），fast
  deadline scheduler 最大检查延迟目标 ≤10ms；oracle 以“阈值后 [0,10ms] 窗口内触发”
  断言，不与 legacy 墙钟时刻逐毫秒相等，单独标为 timing improvement。`media_timeout`
  无流量/仅 RTCP/边界前 1–10ms 合法包到达用例纳入测试。
- 心跳/快照数值统一：`rtp-dataplane-heartbeat-ms` 默认改为 **10ms**（范围 1..500），
  每 poll 迭代/控制检查点 ≤10ms 更新 heartbeat epoch（idle poll timeout 取
  min(next heartbeat, next deadline, next control/coordinator tick)）；`fault-timeout-ms`
  默认 500ms；stats 整份快照仍只控制边界/请求时发布，不因 heartbeat 复制全量 stats。
- Hangup cause 确定映射：MEDIA_TIMEOUT→`SWITCH_CAUSE_MEDIA_TIMEOUT`；max_missed>0
  不 eligible（legacy `-2`）；RTCP 队列溢出/降级不挂机；hangup/transfer/re-INVITE
  保留原 channel cause；socket fatal error/lane fault/quarantine 若 channel 当前
  cause 为 `NONE` 统一使用 `SWITCH_CAUSE_NORMAL_CLEARING`（并记录 `fault_reason`），
  若已有 cause 不覆盖；oracle 以 legacy 同故障注入实际 cause 为 golden，不一致则
  修正映射后重跑。

## 4. 内存序、唤醒、邮箱、RTCP ring 与 token（IO4-01/02/03/04/09、S4-01/02/03）

- **无 data-race 的内存模型**：
  - 所有跨线程共享字段、快照字段、slot/seq/generation/引用计数一律 C11 `_Atomic`
    （禁止普通/volatile 双写）。统计快照采用“全 `_Atomic` 字段 + seqlock 版本”：
    写者 `ver` `fetch_add(1, acq_rel)` 到奇数（release fence 不必依赖）→ 对每个
    快照字段 `_Atomic` `store(..., relaxed)` → `fetch_add(1, release)` 到偶数；
    读者 acquire 读 ver（若奇重试）→ relaxed load 所有字段 → acquire fence/读 ver，
    不一致重试直到稳定；**不设 4 次后返回半更新副本**，可用 `SWITCH_STATUS_RETRY`
    或继续重试（控制线程可 yield），TSAN 必须无报告。数组字段（如 `error_log`）
    用 `_Atomic` 固定元素或全部放入 `_Atomic` 结构；`loss[]` 逐项 `_Atomic`。
  - 唯一唤醒原语冻结为 **eventfd（Linux）/非阻塞 pipe（macOS）**，不再混用 condvar
    作为跨线程生产者→消费者唤醒：`media_plane_wake_t` 含 `_Atomic uint32_t
    pending_bits`、`_Atomic int refcount`、`int wake_fd`（eventfd/pipe）。producer：
    enqueue/fault bit 先写入，`atomic_fetch_or(&pending_bits, bit, release)`，再
    write(wake_fd, 8 字节 counter 1)（EAGAIN 忽略，bit 持久）；consumer：
    `read(wake_fd)` 清 eventfd 计数（EAGAIN 表示已清）→ `atomic_exchange(&pending_bits,
    0, acq_rel)` 取本地 bits → drain 队列/deadline/fault → 再 load pending_bits 与
    检查队列，若非空直接循环，否则带 deadline 阻塞 read；producer 在 exchange 与
    read 之间置 bit+write 会保留 eventfd 计数/写字节，下一读立即返回，无丢失唤醒。
    legacy session wait hook 同时等待旧 cond 与新 wake_fd：`switch_core_session_wake_waiters`
    同时 `signal(cond)` + write(wake_fd)；数据面线程用 wake_fd 带 deadline poll/read。
  - MPSC 控制邮箱冻结为有界序列环（Vyukov 风格）：每槽 `_Atomic uint32_t seq` 初值 i；
    生产者先构造固定大小命令（不持锁），用 `head` ticket/CAS 非阻塞占槽（槽未
    ready 即返回 `MEDIA_PLANE_BUSY`，禁止自旋等待/头阻塞）；store payload（plain/
    relaxed）→ `seq.store(ticket+1, release)` → `head.store(ticket+1, relaxed)`；
    消费者 tail 检查 `seq.load(acquire) == tail+1`，取 payload，完成后
    `seq.store(tail+capacity, release)`，tail 前进；满判定用 head/tail 差。关键命令
    独立环（`rtp-dataplane-key-ring=64`，范围 16..256）与普通环（256），**关键环
    按类型再分保留区**：quiesce/remove 专用 16 槽、pair_add 16 槽、tx_ctl/
    reset_activity 32 槽（不互相占满）；满返回 `MEDIA_PLANE_BUSY`，由调用方重试/
    降级，不静默丢弃也不阻塞 lane。completion 对象 `_Atomic state`（INIT/ENQUEUED/
    DONE/CANCELLED）、`_Atomic int refcnt`（producer+lane 各一）、result/generation；
    timeout/cancel 由 producer CAS state→CANCELLED、release 自己 ref；lane 执行前
    检查 cancelled，完成 CAS state DONE、store result release、write wake、release
    ref；last owner refcount 0 free；迟到 ack 按 generation/seq 丢弃，不触碰已释放
    对象。
- **RTCP 事件内存（IO4-02）**：取消跨线程共享池 lease；改为每 leg 在 lane 池内
  **嵌入式固定环** `rtcp_ring[4]`（每项 2048B 原始字节 + family sockaddr + 解析值
  拷贝；容量配置 1..8，计入 lane 内存/fd 预算）。lane 单写 `head`（`_Atomic
  uint32_t`, release），session 只读 `tail` 前项并拷贝后 `tail.store(..., release)`
  归还；无 pool 归还跨线程问题；满则 `rtcp_event_drops++` + 可靠 fault bit（§5）。
  pair quiesce 后 lane 停写，session 先 drain ring（FIFO fire 事件）再完成降级，
  leg 池释放前确保 tail==head 或已计入丢弃；TSAN/泄漏测试覆盖慢消费/溢出/quiesce。
- **fd 预算与 token（S4-01/IO4-03）**：
  - 配置 `rtp-dataplane-max-fds-per-lane` 默认 **2048**（=1024 legs RTP+RTCP；
    范围 128..16384），`max-legs-per-lane` 默认 1024；`MAX_SLOTS=32768` 固定，
    `pair_add` 统计每条腿 polled fds（RTP alias 1 + RTCP input 1 + 若 output 独立
    且需登记 1，至少 1 可达 3）及非 poll RTCP output fd ownership，预算不足整体
    拒绝 legacy；`maxevents` 64..1024 默认 256，且有效值 clamp 到 `min(config,
    active_polled_fds)`；`maxevents` 与 `MAX_SLOTS` 关系：`maxevents <= MAX_SLOTS`。
  - token **64-bit**：`slot:16 | role:3 | generation:45`（bits0-15 slot，16-18
    role：0=RTP_INOUT、1=RTCP_INPUT、2=CONTROL_FD、3..7 保留；bits19-63 generation，
    45-bit；每次 slot RESERVED/ACTIVE 分配都递增 generation）。每个 **polled fd**
    占独立 slot（slot 表项含 leg_slot/fd_kind/fd/generation/state）；epoll `data.u64`
    与 kqueue `udata` 都直接存放 token；事件处理必须校验 slot<MAX_SLOTS、
    state==ACTIVE、token.role == entry.role、token.generation == entry.generation、
    且 kqueue `ident == entry.fd`（不匹配计 `stale_event_drops` 并丢弃）。控制
    eventfd/pipe 用固定 role=CONTROL_FD slot（不参与 leg 复用）。RTCP output 若与
    input 不同对象且只发送不 poll，登记在 ownership/budget 表但无 poll slot/token。
  - generation 45-bit wrap 不可实际发生；若检测到 wrap 该 lane `DRAINING` 不再新
    pair；测试用 debug hook 模拟 32/45-bit wrap + role mismatch + RTP/RTCP 同批
    同时可读 + kqueue ident 校验。
- **burst/mmsg 与 send 契约（IO4-04）**：阶段 1 默认 `batch=1` 严格
  `recvfrom+sendto`，不启用自动 burst；仅显式 `rtp-dataplane-batch>1` 时在 Linux
  使用 per-fd `recvmmsg`：mmsghdr/iovec 在 lane 初始化时**预分配并常驻复用**，每轮
  仅重置 `msg_len`/不 memset 整数组；不实现自动迟滞（留阶段 2 数据后再定）。发送
  首期只 `sendto(MSG_DONTWAIT)`；`sendmmsg` 仅作为 floor/benchmark 评估模式（非
  首期实现），若后续启用需另评审部分发送语义。JSON 记录每批返回包数直方图、
  batch>1 次数、EAGAIN 计数。若后续启用同 fd sendmmsg：冻结预分配 seq、前 k 个
  `msg_len>0` 为成功消费 seq/计成功、失败/未发按 tx_drops 但 seq 已消费，语义与
  sendto 失败等价；不跨 fd 合并。
- **lane 控制唤醒与轮询预算（IO4-09/S4-08）**：pollset 注册 CONTROL_FD（eventfd/
  pipe）token；producer 入队后同时写 lane eventfd 唤醒阻塞 epoll/kqueue；
  `poll_wait` 超时 = `min(next_heartbeat_deadline, next_snapshot_deadline,
  next_deadline, control_tick)`；每轮数据事件处理**切片化**：每处理最多
  `rtp-dataplane-control-check-packets=64` 个包或 `max-fd-packets=batch`（默认1，
  条件 burst≤32）后即检查一次关键邮箱非空原子标志与 heartbeat，且单轮总数据包
  不超过 `maxevents * batch`（默认 256）；关键命令（quiesce/remove/pair_add）在
  当前单包完成后、下一包前处理，剩余 ready 事件留到下一轮或丢弃（按 quiesce）；
  `heartbeat_epoch` 每 ≤10ms/每切片更新，保证 flood 下 quiesce ack ≤ control-timeout
  和心跳间隔有界；flood 注入测试断言。
- **故障隔离策略（S4-05/S4-06/S4-07）**：
  - 关键命令满/超时分级：`pair_add` 入队失败/超时且 heartbeat 新鲜 → 直接返回
    失败、rollback legacy（不 quarantine）；`quiesce/remove` 入队满 → 专用保留
    槽/有界重试（退避 1..10ms），仍失败但 heartbeat 新鲜 → 停留 `QUIESCING/
    WAIT_RECLAIM`，**禁止 close/replace/free**，session 可先 channel hangup 但
    fd/slot 等 lane 回收，不立即 quarantine/不级联误挂机；`tx_ctl/reset_activity`
    BUSY/超时 → 返回 BUSY/计数（tx_ctl 可触发降级，reset 可重试/快照兜底），绝不
    quarantine；仅 heartbeat 超过 `fault-timeout-ms` 未更新或 supervisor 确认 lane
    fault → `LANE_FAULT_QUARANTINED` + 立即安全挂机（§6.4）。
  - lane 级 `_Atomic uint32_t lane_control_flags`（DRAIN_ALL/STOP）用于 shutdown/drain：
    supervisor 置位并 wake control fd；lane 每 poll 迭代/切片检查，停止新 RX/TX、
    检查每 leg `QUARANTINE/FAULT` 持久标志（lane 从停顿恢复时在任何 recv 前先停
    quarantined pair），分批发布快照并发一个汇总 completion，不逐 pair 占关键环；
    drain 完成后释放 pool 前处理 handle ref（下条）。
  - **handle/registry 生命周期**：全局 `media_plane_registry_t` 带 refcount，包含
    lane 元数据/slot 表；data pool 单独受 registry ref 保护。session 对 lane 持
    handle ref（`handle_acquire/release`），每次 API 先 ref 校验 state RUNNING/
    DRAINING/STOPPED：STOPPED 返回 `LANE_STOPPED` 不查已释放表；drain 先置 STOPPED
    并等待所有 handle ref 归零（超时则 quarantine/进程退出回收）再释放 pool；
    session destroy release handle ref；补 drain 期间/完成后并发 get_stats/quiesce/
    destroy 的 ASAN 无 UAF 测试。
- **RTCP 发送事务（A4-06/V4-06）**：session 不再自己构造最终 SR/RR 写 stats；只发
  `rtcp_generate_tx(leg, generation, deadline_epoch)` 关键命令；lane 在自己的线程内
  冻结当刻入向统计构造 SR/RR/SDES，经 rtcp_sock_output 发送；仅发送成功后原子更新
  `stats.rtcp`、`rtcp_sent_packets++/rtcp_last_sent`、period 字段与
  `rtp_since_last_report=0`；失败不更新成功统计（按 legacy 失败路径明确 period
  是否重置并由 oracle 冻结）；返回值/完成事件带所需字段给 session 生成事件/日志。
  `stats.rtcp` 写者只有 lane，session 只读快照。
  - 计数拆分：`sr_packet_count_total`（累计成功发送 RTP 包，SR pc，32-bit 回绕）与
    `rtp_since_last_report`（成功发送后自增，SR 后清零，用于 SR/RR 判定，复刻 legacy
    `sent_pkt_count`）；SR `oc`=累计成功发送 payload 字节；`rtcp_sent_packets<4`
    时周期保 4000ms、之后按 `rtcp_interval`，比较运算符/单位按 legacy 冻结；发送
    失败/hold/disable 的 period 重置行为逐项对照 legacy 并写入 oracle。
- **RTCP 事件/校验语义（A4-05/V4-03/V4-04）**：
  - `SWITCH_EVENT_RECV_RTCP_MESSAGE` 仅按 legacy `rtcp_fresh_frame` 规则：纯解析器
    对 SR/RR（含复合包解析结果）置 fresh 后才入队/触发；SDES-only/BYE-only/APP/FB
    不触发；同 datagram 多 SR/RR、单 poll 窗口多次 RTCP 的合并/最新帧语义与
    `rtcp_frame` 持久字段（RR 保留上次 SR 的 ssrc/ntp 等，`loss_avg` EMA、`rtt_avg`、
    report_count/MAX_REPORT_BLOCKS 截断）逐项按 legacy parser 实现并做 oracle 用例
    （SDES-only/BYE-only/SR+SDES/连续两 SR/RR/RR-without-prior-SR）。
  - `Last-RTP-Timestamp/RTP-Rate` 取 lane 在产生事件时保存的最后合法 RTP 头 ts 与
    `read_impl.rate`（即 legacy read_frame 值的对应快照），明确与“接收时刻”差；
    若首次 RTP 前事件字段为 0 并与 legacy golden 对齐。
  - **有意安全差异表（RTCP）**：fast 丢弃源地址不匹配（精确 `rtcp_remote_addr`
    IP:port，从 pair_add seed 快照取得）、version!=2、长度/类型非法的 RTCP，不更新
    last_activity/统计/事件；legacy 对任意源/version 0 可 success 并重置 timer；
    oracle 对伪造源/version 0/截断/复合非法包分别断言 legacy 原始行为与 fast
    安全丢弃行为（allowed difference 记录）。
  - lane 入队 RTCP 事件后置 per-session wake 对象 `RTCP_EVENT_PENDING` bit（release）
    + 写 wake_fd（§4）；session 唤醒后 drain ring FIFO fire；每 leg 仅一个 pending
    bit 合并唤醒，事件目标唤醒/交付延迟 ≤10ms（测试断言）；ring 满置可靠 fault
    位并唤醒（§5）。

## 5. 可靠 fault / wake 对象所有权与 lane 生命周期（S4-03/S4-05/S4-06/S4-07）

- 新增 refcounted `media_plane_wake_t { _Atomic uint32_t pending_bits;
  _Atomic uint32_t fault_bits; _Atomic int refcount; int wake_fd; }`：
  session 创建并持一引用；pair_add 时把该对象注册到 lane wake 表（lane 只存
  带 ref 的不透明 handle，不存 session 指针）；lane 合法持有期间可安全置
  `RECV_RTCP_EVENT/FAULT/RTCP_Q_OVERFLOW/PAYLOAD_LEN` 等 bit 并写 wake_fd；session
  destroy 仅 release 自己引用；pair remove ack **或** quarantine 回收完成后 lane
  release 其引用；最后引用者关闭 wake_fd 并 free。wake_fd 仅在最后 release 关闭，
  禁止 session teardown 提前关闭；负向测试覆盖 session 先毁 + 迟到溢出/迟到 ack
  + fd 号复用（dup 新 fd 断言不被旧 wake 唤醒）。
- 可靠 fault bit 集合至少：`RTCP_EVENT_PENDING`（事件唤醒）、`RTCP_QUEUE_OVERFLOW`、
  `PAYLOAD_LEN_DOWNGRADE`、`BAD_PT_DOWNGRADE`、`SOCKET_FATAL`、`LANE_FAULT`；持久
  存于 wake 对象 + leg/pair 原子状态，并在 completion/心跳快照镜像，session 每次
  唤醒/命令/deadline 都检查，防丢失。
- `lane_control_flags` / registry refcount / STOPPED 语义见 §4 对应条目；补
  1024/8192 legs drain、lane 短暂停滞后恢复 quarantine 自停、并行 handle API 测试。

## 6. 媒体 bug 顺序、首包种子快照与 RTP 偏离表（A4-03/A4-08/V4-05/V4-08）

- **Media bug 顺序（A4-03）**：`switch_core_media_bug_add` quiesce ack 后，双方
  session 线程保持在 `WAIT_CONTROL` 暂停态，**先**执行 `SWITCH_ABC_TYPE_INIT` +
  挂链/flags（不持 `bug_rwlock`/channel lock 等 lane，不恢复 read/write）；成功
  后才发 `LEGACY_RESUME` 让双方恢复 legacy bridge；INIT 失败则回滚资源、不挂链、
  再 `LEGACY_RESUME`。remove/pause/resume/flush 同样按“暂停态内执行 → 再恢复”；
  补 INIT 并发/失败回滚/首帧监听测试。
- **进入/退出双向状态快照（V4-05）**：pair_add 前在 coordinator 锁下从两 leg
  legacy `switch_rtp_t` 抓取 seed 快照并随 `pair_add` 传给 lane：
  `ssrc`、最后已发送 seq（`rtp_session->seq`）、last_write_ts、last_rtp_hdr、
  inbound/outbound/rtcp stats 全字段、`check_jitter/do_mos` 内部状态
  （jitter_lead/consecutive_flaws/old_mean/next_stat_check_time/last_seq/
  last_read_ts/prev_read_ts/bad_stream/recovering_stream/clean_stream/
  missed_count）、`last_media`→单调 ns 换算值、`rtcp_sent_packets/rtcp_frame/
  rtcp_fresh_frame/send_rr/peer_ssrc/last_rpt_*`、src/remote/rtcp_remote addr、
  generation。lane 首包 SSRC == legacy ssrc、输出 seq = last_sent_seq + 1
  （16-bit 回绕），stats/RTCP 从 seed 续写。退出回交：`rtp_session->seq =
  last_sent_seq`（legacy 写路径预自增后得到 last+1）、ssrc 不变、恢复上述全部
  内部字段与 stats/last_media 反向换算；测试双向切换首包 seq/SSRC 无跳变/重复/
  丢失、SR pc/oc 连续、CDR/stats 连续。
- **RTP 有意偏离表（A4-08/V4-08）**：在 v4 §3 表后追加冻结矩阵，逐项列
  legacy proxy 行为 / fast 行为 / 输出 seq/stat/RTCP 期望 / oracle 判定：
  - 5..11B 短包、version!=2、CC/X/P、未知 PT、帧长不符：legacy proxy 原样转发
    （仅 <5 skip/源检查）；fast 按 §3 丢弃；`bad_pt` 与 `bad_frame_len` 均为
    **每 leg 100ms 滑动窗口内累计 3 个合法 RTP 头异常包**触发可靠 `DOWNGRADE_REQUIRED`
    bit（reason 区分）+ coordinator quiesce → `LEGACY_PERMANENT`；单/双包只丢弃计数；
    同批 recvmmsg 剩余包按 quiesce 丢弃不耗 seq，socket 未读/残余包归 legacy；首包
    差异及降级过渡 seq/stat 以该矩阵为 oracle；不再声称畸形流逐包相等。
  - 输入 SSRC 变化：legacy proxy 固定输出 ssrc + 输入 ts；fast 同样固定输出 ssrc、
    保留输入 ts，计 `input_ssrc_changes`，不降级；PDT/多 PT：输出 PT = 输入 PT
    原样保留并须命中白名单集合（单 PT 协商等于固定）；多 PT 协商首期 eligibility
    拒绝（默认 deny），避免歧义。
  - sendto 失败：`EAGAIN/ENOBUFS/EINTR` fast 丢弃计 drop、seq 已消费、成功统计不增；
    其它硬错误（`EPIPE/ECONNREFUSED/EBADF/EMSGSIZE` 等非瞬态）fast 标记
    `SOCKET_FATAL` 可靠 bit、停 pair、session 走 legacy hangup 流程（若 cause NONE
    用 NORMAL_CLEARING），oracle 对比 legacy 注入实际行为并记录；若接受差异需在
    验收签字表列明。
  - quiesce 丢弃、RTCP 溢出降级也列入该表。

## 7. Stage 1 harness / oracle / 文档门禁（B4-01..B4-09、IO4-05..08/10）

- **B4-01/B4-05/B4-06**：Stage 1 新 harness（取代 fs_stage0 作为验收工具）必须
  把 `path_proof.ok && oracle.ok` 都纳入进程退出码；`oracle.ok` 包含全部结构字段
  （bad_version/bad_pt 白名单参数化/bad_len/bad_frame_len/bad_ccxp/source/
  seq_gaps/ssrc_changes/payload_mismatch/marker_mismatch/seq_map/ts_map/ssrc_map/
  pt_map）；payload 逐包唯一（leg/seq/nonce）；`peer_rx_forwarded_valid` 在 oracle
  校验通过后才计数为主指标 `cpu_us_per_peer_forwarded_pkt`；窗口/累计字段分离，
  JSON 输出 FS rx valid/tx attempt/success/drop/peer tx/rx/各层 drops/RTCP 包，
  修正旧报告失实声明；run runner 动态端口、JSON schema 校验、失败即停非零退出、
  保留证据、不覆盖数据目录。
- **B4-02/B4-03**：主验收档（由 Owner 选定生产档 2000/5000 calls，Linux 2000/5000
  calls 至少各 5 次交错 legacy/new，RTCP-off/on 分开）重复 ≥5，report median/min-
  max/IQR/95% CI（n≥5，IQR/median≤10% 否则加跑）；有效 run 公式冻结：
  `loadavg1_start <= max(2.0, 0.5*ncpu)` 且 `loadavg1_end <= max(2.0, 0.75*ncpu)`
  （自身负载计入需记录）、`abs(actual_pps - target)/target <= 1%`、
  `peer_tx_errors == 0`、lossless 定义 `|peer_tx - peer_rx_valid| / peer_tx <=
  0.2%`（边界按 seq/窗口对齐，不用含 warmup backlog 的累计值）、lat_clipped==0
  或单独标 diagnostic；不满足标 `valid:false` 且不进阈值/汇总；Stage0 历史单次/
  lossy 数据全部标 preliminary/acceptance:false；主验收窗口 ≥4s measure + ≥2s
  warmup + ≥10s idle（缩短需 Owner 同意）。
- **B4-04/IO4-05/06/08**：当前 `lane_floor` 标注 simplified syscall reference，
  非 production floor；修正 tool：输出 tx_errors、sendmmsg partial/错误、lane 测量
  窗口计数快照（events/polls/rmm/bgt 与 tx/rx 同边界）、lat_clipped 与字段名
  `p50_lower_bound_bucket_us`/`p99...`，不再把含 backlog 行标 lossless；Stage1 新
  production-like floor 必测矩阵：1000/4000/10000 sockets、lanes 1/2/4/8、
  batch=1/条件 burst/显式16、RTCP-off/on、epoll/kqueue(或 Linux epoll) 以及
  busy-poll 和 io_uring multishot/AF_XDP 原型（per-pkt、批大小/直方图、syscall
  分类、lane 负载、drop/EAGAIN、p99 精确），不满足时继续优化；floor 不因高/低
  改 10x 口径。
- **B4-07/08**：JSON schema v1 字段/构建身份（commit、binary/lib sha256、CFLAGS、
  config snapshot、host/kernel/CPU/loadavg start/end、valid/失败原因、syscall/RSS/
  latency/RTCP）落地；历史报告中的“待 Owner/降档/不可达”旧章节标注“Owner 决策前
  观察，已被 v4/v4.1 §8 取代”；修正 `گزارش` 拼写、重复标题/交叉引用、proxy-ticking
  命名（`proxy_media(non-timer)`）、Stage0/mac 数据早于源码说明；v4.1 取代 v4 冲突。
- **B4-09**：验收矩阵：主档 Linux 2000/5000 calls（4000/10000 legs，50pps/leg，
  20ms PCMU/PCMA，RTCP-off/on，5+ reps），macOS 仅参考；1000 calls/10ms ptime
  作为 stress/diagnostic 档记录但不是主通过条件；RTCP-on 基线在 Stage1 落地。

## 8. 更新后的阶段 1 启动执行顺序

1. 第四轮复核（v4.1）：5 位专家快速确认 HIGH/MEDIUM 收敛；未通过则继续修文档。
2. Stage1 harness/oracle 门禁改造（§7）：先落地 schema/exit code/差分 oracle/
   RTCP-on/定位与 floor 工具扩展；复跑基线。
3. 实现 lane 零拷贝数据面（优先级：token/role/slot、C11 内存序/wake/MPSC、
   handoff/bug/seed 快照、eligibility/seed/timeout、RTP relay、RTCP ring/tx、
   quarantine/drain/registry、API 重定向），按 ASAN/UBSAN/TSAN/fuzz 门禁。
4. 用真实 lane 实现跑 2000/5000 calls 与 floor 对照，围绕 10x 差距持续优化
   （批量/结构复用、busy-poll、io_uring multishot、AF_XDP 等），不降档不改口径；
   每里程碑报 Owner，不 push。
