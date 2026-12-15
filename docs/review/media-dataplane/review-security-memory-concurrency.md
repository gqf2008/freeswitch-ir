# 独立评审：事件循环媒体数据面（10x Redesign）——安全 / 内存安全 / 并发与生命周期

评审范围：`docs/review/media-dataplane/redesign.md`（基线提交 `831329c032`），只读评审；
对照仓库实现 `src/switch_rtp.c`、`src/switch_rtp_pump.c`、`src/switch_core_media.c`、
`src/switch_core_media_bug.c`、`src/include/private/switch_rtp_pump.h` 及前序评审
`docs/review/rtp-pump-followup/security-*.md`、`docs/review/security.md`、
`docs/review/memory-safety.md`。本报告不修改设计与源码。

> 说明：本方案尚处于设计阶段（`redesign.md:3` 明确未实现）。以下 BLOCKER/HIGH 主要针对
> **设计契约缺失或自相矛盾**；若不先把这些契约写死，首期实现极可能重演既有 RTP pump
> 评审中的 stale fd（CWE-672）、TX 列表 UAF、barrier 放弃后引用已释放对象、shutdown UAF
> 等问题，且新方案的并发面（跨 lane、lane 直写、RCU/Generation、控制邮箱）比旧 pump 更大。

## 结论（Verdict）

**ACCEPT WITH CHANGES** —— 方向（lane 内直接完成同 codec relay、控制面与数据面分离）合理，
但当前设计在 fd/socket 所有权、跨 lane 发布模型、quiesce/generation、内存回收、热路径无锁
语义五个 BLOCKER 上未给出可实现且可验证的契约；**首期实现开始前必须先完成下列“首期必须
修改项”并更新设计文档**。若设计文档不补齐，建议按 REJECT 处理首期实现。

---

## Findings

### SMC-01 — BLOCKER：fd/socket 所有权、接入/摘除与 close 的协议未定义；generation 不能替代所有权状态机

- 证据：`redesign.md:87-92`（建腿 route_add 前 quiesce/确认；退出/回退 quiesce + route_remove、
  “lane 排空并确认后恢复 legacy；使用 generation 防止旧 fd/旧事件复活”）、`:29`、`:65-77`、
  `:95-96`。既有实现显示同一 `switch_rtp_t` 的 socket 可在大量路径被替换/关闭：
  `src/switch_rtp.c:3273-3330`（`enable_remote_rtcp_socket`）、`:3413-3565`
  （`switch_rtp_set_local_address`）、`:3680-3749`（`switch_rtp_udptl_mode`）、
  `:3753-3811`（`switch_rtp_set_remote_address`）、`:5851-5878`（`switch_rtp_kill_socket`）、
  `:5920-6060`（`switch_rtp_destroy`），以及 `switch_rtp_set_flag` 对 VIDEO/UDPTL/RTCP_MUX
  的 detach（`:6115-6174`）。前序评审已记录 fd 别名/旧 close 与 stale fd 历史：
  `docs/review/rtp-pump-followup/security-fd-review.md:38-99`、
  `docs/review/rtp-pump-followup/security-fd-qa.md:298-301`。
- 触发/影响：
  1. **谁拥有 fd**：设计既说 lane 直接收/发，又说 socket 属于会话/APR；没有定义
     “ACTIVE 时只有 lane 可 read/write/close，session 只能通过控制邮箱请求切换”的
     ownership 状态机。若 session 线程在 lane 仍持有 fd 时 close（如 re-INVITE 换族、
     hangup、DTLS/RTCP 激活、T.38/视频切换），lane 可能 `recvmsg/sendmsg` 到已关闭或
     被复用的 fd（CWE-672 类 stale fd，甚至发到别的连接）。
  2. **fd ABA / stale event**：`redesign.md:65` 计划 “pollset 事件直接携带 leg 指针” 并按
     fd 建 O(1) 表。epoll/kqueue 已返回的事件缓冲，或 kqueue 在 close 前已入队的 event，
     可在 fd 关闭后仍携带旧 `udata`/fd；若 fd 号被新 socket 复用，fd 表会把事件误认成
     新 leg。仅靠 generation “防止旧事件复活”不够：必须定义事件校验点在解引用 leg 之前，
     且在事件关键区（epoch）内保证 leg 不被释放。
  3. **重复/非法 fd**：RTP/RTCP fd 相同、fd 已关闭、非 UDP socket、family 与地址不匹配、
     fd 属于另一 leg，均未要求拒绝；旧 pump `src/switch_rtp_pump.c:897-1006` 也没有
     完整校验（仅 `rtp_fd < 0`）。macOS kqueue 对同一 fd 重复注册或错误 family 处理与
     epoll 不同。
  4. **关闭顺序与失败**：没有规定 close 前必须完成：route_remove ack → 取消 poll 注册 →
     等待 lane epoch barrier（覆盖正在执行的 `recvmmsg`/`sendmmsg` 批次与所有跨 lane
     引用该输出 fd 的 TX 包）→ 才能由唯一 owner 调用 `switch_socket_close()`；也没有
     规定 close 失败/超时、控制邮箱满、lane 卡死时的降级与 quarantine（参考旧 pump
     barrier 超时后只能泄漏 entry，`src/switch_rtp_pump.c:310-345, 1008-1039`）。
- 修复建议：
  - 在设计文档中画出显式 leg/socket ownership 状态机（如 `LEGACY_OWNED` →
    `HANDOFF_PENDING` → `LANE_OWNED` → `QUIESCING` → `LEGACY_OWNED`/`RELEASED`），
    每个状态下谁可读、谁可写、谁可 close、哪些命令合法。
  - fd 注册表条目不可只按 fd 索引：至少持有“fd + 唯一 socket token/leg generation +
    poll 注册 token”，事件返回后先校验 token/generation 与 fd 仍打开且属于该 leg；
    kqueue 需 `EV_DELETE` + 关闭后失效旧注册，事件处理必须处于 epoch 读侧临界区。
  - 规定唯一的 fd 生命周期入口：session 不能直接 close；所有 socket 替换路径
    （re-INVITE/ICE/DTLS/RTCP/本地地址改变）统一走 quiesce+route_remove，等待 lane ack
    与全部相关 epoch 完成后再关闭；失败/超时不得释放或关闭仍有 lane 引用的对象，
    明确计入 quarantine 并告警。
  - 校验 fd ≥ 0、非重复、socket 类型/族匹配、端口/地址合法；校验失败直接拒绝
    route_add 并走 legacy。

### SMC-02 — BLOCKER：跨 lane “每 lane SPSC TX 队列” 自相矛盾；无锁发布、唤醒与内存序未定义

- 证据：`redesign.md:29`（跨 lane 批量 TX 队列）、`:30`（热路径无锁、无每包原子、无每包
  跨线程唤醒）、`:77`（“跨 lane 走每 lane SPSC TX 队列，按批唤醒目标 lane”）、`:80-81`
  （统计/seq/ts 偏移 lane 本地更新）。对比 `src/switch_rtp_pump.c:1193-1267`（旧实现用
  `lane->tx_lock` + `entry->lock`，仍有锁和每包临界区）。
- 触发/影响：
  1. **SPSC 模型错误**：若“每 lane 一条队列”是目标 lane 的单一队列，则任意多个源 lane
     同时向同一目标 lane 入队就是**多生产者**，违反 SPSC，会破坏 head/tail、丢包、
     重复发送或写坏槽位，属数据竞争 UB。
  2. **无每包原子 vs 跨线程发布矛盾**：跨 lane 队列的单生产者/单消费者即使无锁，也至少
     需要 C11 `_Atomic`（或显式 release/acquire 屏障）发布 head/tail 和数据槽；若按字面
     声称“无每包原子”而使用普通 volatile/裸读写，C 标准下是 data race（TSAN 必报），
     字节 tearing/重排可让目标 lane 看到未初始化槽位。统计/seq 偏移若由 lane 写、控制面
     或另一个 lane 读，同样必须原子/快照或单独所有权。需要明确“无锁”≠“无原子”（至少
     每批一次 release/acquire/seq-cst，或放宽为 per-batch 原子）。
  3. **missing wakeup**：生产者入队与目标 lane 检查队列后进入 poll/睡眠之间的窗口
     未定义唤醒协议（self-pipe/eventfd 的写后读、检查后写、还是 `poller` 的水平触发）；
     若目标先检查空再睡、生产者后入队且唤醒丢失，包会滞留在队列直到下次超时/流量，
     延迟/超时/乱序。
  4. **槽位索引与回绕**：沿用 32 位 head/tail + `% nslots` 在非 2 的幂 slots 时回绕
     别名（旧评审 `docs/review/memory-safety.md:MS-08`）；队列满时的丢弃/背压策略、
     计数、是否返回错误给源 lane 均未定义；无界排队会造成内存放大/DoS。
  5. **内存所有权**：队列槽里是指针还是拷贝？若零拷贝传 packet pool buffer，目标 lane
     未发送/丢弃前源 buffer 不能回收；若拷贝，则“跨 lane 零拷贝”不成立且拷贝长度/上限
     未定。generation 变化/目标 leg 被拆后，队列中旧包必须可识别并丢弃，且不能引用已
     释放的目标 socket/leg。
- 修复建议：
  - 明确队列拓扑：推荐每 (source lane, target lane) 一条 SPSC（或每源/目标组合的
    lock-free ring），或每目标 lane 的 MPSC；禁止把多生产者单队列当 SPSC。
  - 在设计中写死原子类型、内存序、对齐（`alignas(64)`）、head/tail 64 位或强制 2 的幂
    掩码、批发布/批消费、wakeup 协议（入队 release store 后 wake；消费者 drain 后
    在等待前再次检查 head，必要时使用 eventfd 非阻塞写/水平触发 self-pipe），以及队列满
    的明确 drop/统计/不阻塞策略。
  - 定义跨 lane buffer 所有权转移/引用计数或拷贝策略，队列条目携带 `leg_id +
    generation + target socket token`，消费端校验失败即释放并计数。
  - 把“无锁/无每包原子”改为可证伪表述：例如“无 mutex、无 per-packet RMW；每批一次
    release/acquire 发布，热路径计数器仅 lane 写并用快照/seqlock 读取”。

### SMC-03 — BLOCKER：quiesce/route_add/remove、generation 与 ack 状态机缺失；teardown 卡死与 stale ack 风险

- 证据：`redesign.md:87-92`、`:95-96`（控制面通过 lane 邮箱串行执行、拆腿释放前等 lane
  ack）、`:102-106`（会话只等控制事件/定时）、`:182`（eligibility 与回退语义必须冻结）。
- 触发/影响：
  1. **quiesce 线性化点与持续 flood**：设计说“lane 排空并确认后恢复 legacy”，但未定义
     “排空”的边界。远端可无限高速发 RTP/RTCP/DTMF，socket 内核队列/ring 永远不空；
     若 quiesce 等“ring 为空”，hangup/re-INVITE 会无限等待，teardown 卡死。必须先定义
     线性化点：收到命令后 lane 停止将该 leg 的新包路由（新包入 legacy/缓冲或丢弃并计数），
     只处理命令之前已 commit 的有限批次，然后 ack；不能等攻击流量停止。
  2. **控制命令并发与 stale ack**：同一 leg 的 route_add/route_remove 可能来自信令、
     re-INVITE、hangup、媒体 bug、RTCP 自动调整等不同线程；设计未规定命令队列是否 per-leg
     有序、ack 如何携带 sequence/generation、旧命令的延迟 ack 如何被拒。若旧 ack 在新
     route_add 后到达，状态机可能把 leg 误标记为可释放/legacy，随后旧 lane 仍写 fd 或
     新 lane 已释放对象（ABA）。
  3. **会话线程与 lane 互等**：若 session 持锁发命令并等待 lane ack，而 lane 处理控制
     事件时需要 session 锁或控制事件队列满被阻塞，即死锁。teardown 路径尤其不能无超时
     等待；设计未给出 ack 超时、取消、重试、lane 失联时如何强制隔离 leg/fd 并继续挂机。
  4. **状态切换语义**：route_add 时 socket “接入前完成 quiesce 和确认”没有说明与 legacy
     读循环的交接协议：谁先停 poll、是否需等 legacy 正在进行的 `recvfrom`/`switch_poll`
     返回、已读入 `recv_msg` 的包是交付还是丢弃；切回 legacy 时 lane 已消费/改写的 seq/ts/
     SSRC 偏移、统计、last_rx/tx、RTCP 状态如何交回，否则产生丢包/重复/序号跳变。
  5. **generation 语义**：未定义位宽、回绕、原子类型、递增者、比较位置、是否覆盖所有
     派生结构（route 表、poll token、跨 lane 包、控制事件、统计快照、会话侧缓存状态）。
- 修复建议：
  - 为每 leg 写一个显式状态机与命令协议：单调 `cmd_seq` + `leg_generation`；命令携带
    期望旧 generation，lane 校验失败返回 stale；每条命令有 ack/timeout/cancel；状态
    迁移只能由确认后的 ack 完成；hangup 走不可阻塞的有界超时路径。
  - 明确 quiesce 的线性化规则与持续 flood 下的有限排空策略（“停止新路由后处理至多 N 个
    已收包/一个批次，其余按 legacy 边界处理或丢弃并计数”），ack 前必须完成内存序发布。
  - 定义切换时的数据面状态交接（seq/ts/ssrc 偏移、marker、统计、last_rx/last_tx、
    DTMF/CNG/RTCP 状态），以及交接窗口内的包处理规则（不重复、不乱序、不丢失已 ack 包）。
  - 规定 teardown 永不无超时等待：超时后 label leg `QUARANTINED`，保留内存/不关闭 fd
    或只停用路由，记录告警并保证 session 能继续挂机；由后续确认/进程退出回收。

### SMC-04 — BLOCKER：RCU/epoch/refcount 只是“或”选项，未定义回收模型；stale leg 指针 UAF 风险

- 证据：`redesign.md:95-96`（“控制面更新通过 lane 控制邮箱串行执行，或使用 RCU/epoch
  发布；路由/leg 对象 refcount 保护，拆腿释放前等待 lane ack”）、`:65`（事件携带 leg
  指针）、`:29-30`、`:101-106`。旧 pump 的生命周期教训见
  `docs/review/memory-safety.md` MS-01/MS-02/MS-04/MS-05 与
  `docs/review/rtp-pump-followup/security-fd-qa.md:248-251`。
- 触发/影响：
  - “串行邮箱 **或** RCU/epoch”不是可实现契约。若用邮箱串行，lane 自身正在处理的事件/
    批次仍可能持有 leg/route/socket 指针；若用 RCU，未说明 quiescent point 在哪里、谁
    推进 grace period、如何跨所有可能持有目标 leg 的 lane（跨 lane 路由时源 lane 也持有
    目标 leg/socket 引用）与 session 线程等待、如何延迟释放。任何遗漏都会在 hangup/
    re-INVITE 后解引用已释放的 leg/route/pmap/socket（UAF）。
  - refcount 若放在每包查找/转发上会与“无每包原子”冲突；若只保护 leg 对象，仍不保护
    被替换的 route 快照、payload map、tap 列表、socket 包装对象。RCU 若在 CPU 注册/
    线程退出边界使用，需定义线程不阻塞（lane 内不得 sleep/调用可能阻塞的 API）。
  - leg 对象若分配在 session pool，则 session 销毁早于 lane 最后一个引用就 UAF；设计未
    说明 leg/packet/control event 使用独立 pool 还是 session pool，以及失败路径清理。
  - 旧 pump 在 barrier 超时后选择泄漏 entry 以免 UAF（`src/switch_rtp_pump.c:310-345,
    1029-1031`），新设计若同样“等 ack 后释放”但取消/超时语义不清，会重复该问题。
- 修复建议：
  - 二选一并写死：推荐**控制面变更通过每 leg 所属 lane 的邮箱串行化**时，路由/配置以
    不可变快照 + 每 lane 批级 epoch/RCU 发布（lane 在每个 poll 迭代/批次结束报告 quiescent，
    控制面等待覆盖所有相关 lane + session 的 grace period 后再释放旧快照/leg）；对象放
    独立 pool/延迟释放队列，禁止使用 session pool。
  - 明确跨 lane 引用的回收：源 lane 对目标 leg 的引用必须纳入目标 grace period，或队列
    条目只携带不可变 `(leg_id, generation, route snapshot)` 并在每一跳校验。
  - 热路径禁止 refcount 原子 RMW；可以每批在 lane 边界做一次 acquire/release 与 epoch
    更新，或采用仅控制面触碰的引用计数（lane 在 quiescent point 统一增减）。
  - 定义 lane 读侧临界区、grace period 超时/告警、session pool 销毁与 lane 释放的先后
    约束，并给出 ASAN/TSAN 可验证的释放顺序。

### SMC-05 — BLOCKER：热路径“无锁/无每包原子”与控制面并发读写缺少字段所有权与内存序契约

- 证据：`redesign.md:78-83`（lane 独占 lane 内 leg 可变状态；统计、seq/ts 偏移本地更新；
  控制面快照；去掉 is_running/tx_lock/epoch 全局锁）、`:95-96`、`:101-106`（超时读取 lane
  统计快照 last_rx/last_tx）、`:180-184`（eligibility/回退/RTCP/DTMF 归属待评审）。
  仓库 `switch_rtp_t` 是共享大结构，含大量控制面/数据面混杂字段：
  `src/switch_rtp.c:409-598`（`flags[]`, `seq`, `ssrc`, `remote_ssrc`, `ts`, `last_write_ts`,
  `last_read_ts`, `stats`, `pmaps`, `remote_addr`, `from_addr`, `ice`, `dtls`, `jb`, `vb`,
  `dtmf_data`, `vad_data`, `session`, `ready`, `max_missed_packets`, `last_media` 等）；
  `switch_rtp_set_payload_map` 在 `flag_mutex` 下替换指针（`:3249-3260`），
  `switch_rtp_get_stats` 在 `flag_mutex` 下拷贝（`:10230-10255`），
  `switch_rtp_break`/`set_flag`/`clear_flag` 可从其他线程改 flags（`:5803-5849`,
  `:6115-6200`），`switch_rtp_destroy` 在持 `flag_mutex` 时关闭 socket/销毁对象
  （`:5920-6051`）。
- 触发/影响：
  - 设计只描述“lane 本地状态”和“统计读快照”，但未给出完整字段分类：
    **lane-only 可写**、**控制面写后 RCU 发布只读**、**必须原子标量**、**只能由 owner
    线程访问**。若 session/控制线程直接写 `flags[PAUSE/MUTE/BREAK]`、`remote_addr`、
    `pmaps`、`max_missed_packets`、`media_timeout`、`payload`、`rtp_bugs`、`seq/ssrc/ts`
    等，而 lane 同时读/改，即 C16 数据竞争（UB、撕裂、编译器缓存旧值）；旧评审
    MS-10/MS-12 已指出类似问题。
  - 统计“快照”未定义同步方式：若 lane 直接写 64 位计数器而控制线程在 mailbox 外读，
    32 位平台上会撕裂，TSAN 报 race；若快照需走控制邮箱，则每次读取（media timeout
    轮询、CDR/API 查询、RTCP SR 生成）都会引入控制面延迟/阻塞风险，lane 被大量统计
    查询淹没时可能优先级反转。
  - 指针型配置（payload map、路由、tap list、remote sockaddr）生命周期未与 lane 读侧
    同步；控制面 replace/free 后 lane 解引用是 UAF（即使“无每包原子”成立）。
  - `last_rx/last_tx` 用于媒体超时（`:103`），若 session 只在定时器醒来读快照，静默对端
    的超时检测时延与旧 20ms/5s 语义需冻结；若用原子读，需定义 release/acquire 与单调时钟。
- 修复建议：
  - 在设计文档增加字段清单/表：每个跨线程字段的 writer 线程、reader、同步原语
    （immutable RCU snapshot / `_Atomic` relaxed/acquire-release / per-lane published
    snapshot / session-only）、时钟源（`switch_micro_time_now()` 单调时钟）与不变式。
  - 建议：lane-only 状态（seq/ts offset、last_rx/time、dataplane stats）由 lane 独占；
    控制面配置（payload map、路由、peer socket/addr、mute/pause/DTMF 策略）通过每 leg
    不可变快照 RCU 发布，lane 每批读取一次快照；flags 用原子位图或合并进快照；统计由
    lane 在批边界发布 seqlock/双缓冲快照或 per-field relaxed atomic（64 位用 `_Atomic
    uint64_t`），session 侧只读快照，不能直接读 lane 写字段。
  - 禁止 lane 解引用 session/channel/媒体 bug 等 session-owned 指针，除非有独立 ref/RCU
    且操作非阻塞；所有控制面 API（set_flag、break、set_media_timeout、destroy 等）统一
    改走控制邮箱或标记为 init/owner-only，并从设计里明确现状调用方清单。

### SMC-06 — HIGH：packet pool / buffer 所有权、send 失败路径与大小边界未定义

- 证据：`redesign.md:72-79`（packet pool 取 buffer、原地改 12 字节 RTP 头、payload 不复制、
  同 lane sendto/sendmsg 完成后回收、跨 lane TX 队列）、`:78-79`（缩小每腿状态）、
  `:157`（100/1000/5000 路 10ms/20ms 压力）。旧 pump 已有 2048B 截断/ring 放大教训：
  `docs/review/security.md` RTP-PUMP-02/03、`docs/review/memory-safety.md` MS-07/MS-08/MS-11；
  当前旧 pump 以 `MSG_TRUNC` 丢弃超长包（`src/switch_rtp_pump.c:390-410`），新设计未声明保留。
- 触发/影响：
  - `recvmmsg` 一批 iovec 指向 pool buffer；同一 buffer 在 `sendto/sendmsg` 返回后才可
    回收，若 EAGAIN/EWOULDBLOCK、部分发送（sendmmsg 返回小于 vlen）、EINTR、ENOBUFS，
    必须明确是保留重试（需队列/所有权）还是丢弃并立即回收；UDP 大量发送阻塞/队列满
    时若无上限会内存放大，回收错时机会 UAF/重复使用正在发送的 buffer。
  - 跨 lane 转移 buffer 时所有权如何转交/释放未定义；目标 lane 队列满或 generation
    失效时源 buffer 谁释放；若队列拷贝 payload，“零拷贝”只适合同 lane，需明确性能
    口径。
  - 全局 pool 被单条 hot leg 洪水占满会饿死同 lane/其他 lane 所有 leg（HOL/DoS）；
    需 per-leg/ per-lane 配额、预留、水位与降级 dropped 统计；pool 耗尽不能 assert/崩溃
    （旧 `switch_core_alloc` 失败会 assert，见 MS-11），应 fallback legacy 或丢弃并计数。
  - 超长/零长/截断包：需保留 `MSG_TRUNC` 检测与 drop 计数，不能静默截断；max datagram
    上限（例如大于某阈值回退 legacy 或丢弃）、batch 大小与 iovec 数组上限需校验；
    zero-length UDP 不能导致 drain 循环退化（RTP-PUMP-07）。
  - `redesign.md:78-79` “避免 34–68KB 固定 ring”方向正确，但未给出 packet pool 每路/
    全局内存上限、最大在途包数（同 lane 批次 + 跨 lane 队列 + 待回收）及基准口径下的
    RSS 目标，5000 路洪水时容易 OOM。
- 修复建议：
  - 明确 buffer 状态机（FREE → RX_OWNED → TX_QUEUED/TX_INFLIGHT → FREE）与唯一回收点；
  跨 lane 队列条目携带 buffer 所有权/引用计数（per-batch 可用引用计数或所有权 transfer，
  不是每包原子），超时/丢弃路径必须归还。
  - 定义 send EAGAIN/部分成功语义（UDP 允许丢弃并计数，或有限重试队列 + 上限），
  `sendmmsg` 部分返回逐个处理；保留 `MSG_TRUNC` 丢弃并计数；限制最大 datagram 与 batch，
  对 pool 分配失败做非致命降级。
  - 加 per-leg credit/watermark 与 global watermark，hot leg 超额丢弃并计入统计；给出
  pool sizing 公式与测试（flood 单 leg 不饿死其他 leg）。

### SMC-07 — HIGH：外部输入解析、源地址校验与流量分类缺失；反射/放大与解析越界风险

- 证据：`redesign.md:65-77`（lane 收包、原地改 RTP 头、直接转发）、`:93-94`（RTCP/DTMF/
  错误低速上报）、`:38-40`（首期回退 DTLS/SRTP/ICE/RTCP-MUX，但未说 RX 如何识别这些包）。
  现有 legacy 路径的安全约束：`src/switch_rtp.c:7022-7060` 源地址与 ICE 候选校验，
  `:6964-7019` 按首字节/RTCP mux 分类 STUN/DTLS/RTCP/RTP，`:9047-9083` 丢弃小于 12 字节
  或非版本 2 包，`:6562-6601` 校验 negotiated payload map，`process_rtcp_packet`
  `:8177-8233` 做长度/类型检查，`switch_rtp_inject_dos_*` `:6604-6834` 做注入 DoS 统计/
  auto-adjust。
- 触发/影响：
  - **解析越界/UB**：RTP 头重写若未先校验 `len >= 12`、version==2、CSRC count
    (`cc*4`)、extension header (`extlen*4`)、padding 位与最小长度，恶意短包/畸形扩展/
    超大长度可导致越界读或错误偏移；若直接 `(switch_rtp_hdr_t*)buf` 强转还可能违反
    对齐/严格别名（packet pool 对齐、packed 结构需确认）。现有 RTCP parser 对
    `length*4+4` 和 compound 长度有 clamp；新 lane 若自行分类/解析必须同等或更严格。
  - **源认证与反射/放大**：lane 直接把收到的 datagram 改头转发给配对腿。若不复刻
    legacy 的 `switch_cmp_addr`/ICE/auto-adjust 源校验，远端可伪造源地址注入媒体或利用
    数据面做 UDP 反射/放大；也可能把来自非协商源的 STUN/RTCP/DTLS 错当 RTP 转发。
  - **流量分类**：设计只说首期 DTLS/SRTP/ICE/RTCP-MUX 回退 legacy，但未规定已处于
    FAST_RELAY 的 leg 收到 STUN/DTLS/RTPFB/RTCP/DTMF/未知首字节时如何触发 quiesce 回退。
    若 lane 盲目按 RTP 转发，会污染对端媒体流、绕过安全策略，或被用来反复触发状态切换。
    RTCP-MUX/SRTP 虽首期不 eligible，仍需在 lane RX 明确检测并上报/丢弃。
  - **控制事件放大**：攻击者可高速发送 RTCP/DTMF/错误触发包；`:93-94` 若每个都写入
    会话控制事件队列，可造成无界队列/内存增长或 session 线程被唤醒风暴（CPU/延迟 DoS）；
    RFC2833/CNG/mute/pause/DTMF 语义若 lane 直接转发同时上报，可能重复/遗漏事件。
  - **payload/PT/mapping 边界**：SDP/negotiated mapping 传入 lane 前需校验 PT 范围/
    协商状态/mapping 完整性；不可信任外部 SDP 字符串或重复/冲突 map 导致索引越界或错误
    改写。SSRC/seq/ts 改写需保持 16/32 位回绕语义（`ts_normalize` 现有逻辑见
    `src/switch_rtp.c:9560-9620`），防止算术溢出/错误 offset。
- 修复建议：
  - 写死 lane RX 安全校验顺序：长度/版本/CSRC/extension/padding 与最小 RTP 头校验 →
    源地址/ICE 候选/端口校验（复刻 legacy，失败计入注入统计并丢弃）→ 流量分类
    （RTP/RTCP/STUN/DTLS/DTMF/CNG/未知）→ negotiated PT/SSRC/payload map 校验 →
    仅对合法媒体执行原地头改写；畸形/超长/短包/未知流量不得转发，按类别 drop+计数，
    必要时上报控制事件并触发回退。
  - 明确首期 FAST_RELAY 收到 STUN/DTLS/RTCP-MUX/新 SSRC/非协商 PT 时的行为：默认丢弃并
    计费+限速上报，或 quiesce 回退 legacy；需定义阈值/防抖，避免外部包反复拉高控制面
    开销。
  - 控制事件队列必须无界变有界、合并/限速（例如每 leg 每时间窗配额），满时丢弃并计数，
    绝不在 lane 阻塞等待 session。
  - 对 SDP 传入的 PT/payload map/ssrc 配置做显式范围与一致性校验，拒绝畸形 mapping 并
    保持 legacy 路径。

### SMC-08 — HIGH：控制邮箱/控制事件队列的生命周期、死锁、锁序与优先级反转未定义

- 证据：`redesign.md:82-83`（控制命令通过 lane 控制邮箱批量处理）、`:93-96`（低速写入
  会话线程控制事件队列；控制面串行邮箱；热路径不可 sleep/阻塞）、`:102-106`（session
  只等控制事件/定时）、`:182-184`。旧 pump 已暴露全局锁跨等待/优先级反转问题：
  `docs/review/security.md` RTP-PUMP-01、`docs/review/memory-safety.md` MS-01/MS-02/MS-05。
- 触发/影响：
  - **命令对象生命周期**：调用方（session 线程）常把命令/参数分配在 session pool；
    若投递后只等 ack，lane 读取前 session 超时/挂机销毁 pool 即 UAF；若同步等待，
    又需定义命令何时可取消/回收。设计中 ack 协议缺失。
  - **锁序/死锁**：session 可能持 `write_mutex`/`flag_mutex`/channel 锁等调用 socket
    替换或 hangup；若等待 lane ack，而 lane 处理命令或上报控制事件时试图获取 session
    锁/媒体 bug 锁/同一 `flag_mutex`，构成环形等待。必须规定 lane 永不获取 session-owned
    锁，控制事件投递使用无锁/独立锁的有界队列。
  - **优先级反转/饥饿**：一条 lane 处理大量 leg 和高速数据；若每轮 poll 先处理完所有
    socket 批次/大 flood 才看控制邮箱，quiesce/hangup/route_remove 可能被长期饿死；
    反向地，若控制邮箱无界或处理不设预算，控制面风暴也会拖慢数据面。需要 per-iteration
    batch budget、在批间检查控制命令、控制命令优先级/配额。
  - **控制事件队列满**：若 lane 阻塞等 session 消费队列，则 session 等 quiesce ack 时
    直接死锁；必须规定非阻塞入队/覆盖/合并/drop 及计数策略。
  - **missing wakeup**：session 从读媒体改为等待控制事件/定时（`:105-106`），事件入队
    与 session 条件变量 wait 的检查-睡眠竞态未定义；事件丢失会让 session 睡到下一 tick
    或永久（无 timer 时），导致 DTMF/RTCP/错误/挂机延迟甚至卡死。
  - **global lane 生命周期**：`route_add/remove` 与 lane shutdown/global shutdown 并发
    时的邮箱关闭/排空、失败返回值、重启初始化未定义（旧 MS-05/RTP-PUMP-05）。
- 修复建议：
  - 设计无锁或有界 SPSC/MPSC 控制邮箱 + per-command 独立内存（由 lane 在消费后或
    session 在收到终端 ack 后释放，需明确定义）；命令包含 `cmd_seq`、`leg_id`、
    `generation`、完成回调/条件变量与超时；超时取消需保证 lane 不再访问命令内存
    （引用/quarantine 协议）。
  - 规定锁层级：lane 只使用 lane-local / 控制队列 / leg 内部锁，不进入 session 锁；
    session 不得在持锁等待 ack（或列出允许持锁的精确集合），统一“投递 → 解锁/继续 →
    在无锁路径等待或异步完成”模式，避免死锁与优先级反转。
  - 定义事件队列有界大小、合并/限速、非阻塞 drop 策略与计数；session 等待协议采用
    单调时钟超时 + 事件计数/条件变量正确检查-等待（事件队列锁下检查并注册 waiter，
    入队后 signal/eventfd）；静默对端仍由定时器（如 20ms/媒体超时 housekeeping）兜底。
  - 全局 shutdown 定义状态机（draining → stopped），保证在途 attach/route_add/控制
    命令安全返回错误，内存/fd 只在所有引用/epoch 完成后释放。

### SMC-09 — HIGH：阶段 3 录音 tap 在 lane 内写文件/编码违反“不阻塞”并造成 HOL；tap 列表生命周期未定义

- 证据：`redesign.md:108-111`（“lane 内维护 tap 列表：per packet copy 到 batch/ring，
  由 lane 内 sink 批量写文件/编码；不唤醒会话线程”）、`:96`（热路径不可 sleep/阻塞）、
  `:38`（媒体 bug/录音阶段 3）、`:182`（录音触发回退/eligibility）。
- 触发/影响：
  - 文件写入/编码器调用（磁盘慢、NFS/满盘、编码器初始化/内部锁/内存分配）可能阻塞 lane
    线程；同 lane 上所有 leg 的 RTP 转发都会停顿（head-of-line blocking），远端可通过
    触发录音或制造磁盘背压放大为全 lane 丢包/超时。这与 `:96` 矛盾。
  - tap 列表增删与数据面每包遍历并发，需 RCU/epoch/锁；设计中未定义 tap 对象归属、
    per-packet copy buffer 所有权、batch/ring 溢出策略、关闭录音时未刷数据/编码器资源
    释放、tap 回调/媒体 bug 生命周期。若 tap 直接访问 session/媒体 bug 对象（如已有
    `switch_core_media_bug.c:794-960, 1339-1431` 的 bug_rwlock 语义），lane 与 session
    并发增删会 UAF/死锁。
  - 多 tap 或高 pps 下每包拷贝与批量缓冲内存无上限，洪水/多路复用导致内存膨胀；磁盘
    错误/写失败无退出/降级策略。
  - 录音语义（payload 解码、DTMF、暂停、tap flags）与 lane 已改写的头/seq/ts 一致性未定义。
- 修复建议：
  - 首期（阶段 1/2）禁止在 lane 内做任何 tap/编码/文件 IO；阶段 3 必须把 tap sink 放到
    独立线程/独立队列（有界 SPSC/MPSC、非阻塞 enqueue、溢出 drop+计数），lane 仅做有界
    拷贝/引用转移，绝不在 lane 调用文件/编码器。
  - 明确 tap 注册/注销走控制邮箱或 RCU，tap 对象独立生命周期/refcount 按批回收；录音
    打开/关闭更新与 route 状态迁移原子化（或直接回退 legacy 以冻结语义）。
  - 定义 per-leg/per-tap 内存上限、背压与降级（例如队列满时丢弃并设置错误/自动停止
    录音）、文件错误处理与资源释放；明确 tap 输出与 legacy/改写后包的语义一致性。

### SMC-10 — HIGH：配对 route_add 原子性、half-relay 与 lane 迁移未定义

- 证据：`redesign.md:29`（同 bridge 两腿优先同 lane；跨 lane 支持）、`:87-98`（route_add/
  route_remove、lane 负载分配不用 `fd % threads`）、`:117-119`（`switch_media_leg.c`：
  “leg 注册/迁移”）。仓库建桥/媒体状态机在 `src/switch_ivr_bridge.c:558-618,
  782-830` 读帧并转发，`src/switch_core_media_bug.c` 等可在任意时刻改变媒体状态。
- 触发/影响：
  - 两条腿分别执行 route_add 时存在窗口：第一条腿已进入 FAST_RELAY，其伙伴腿尚未加入
    或仍是 legacy。期间到达的 RTP 包若没有完整配对路由，可能被丢弃/缓冲无界/错误转发；
    若 route_add 第二条腿失败（lane 满、内存/fd 校验失败），第一条腿必须可回滚，否则
    half-relay 状态泄漏/丢媒体。
  - 同 lane 配对/负载分配在控制面完成；若 lane 上已有活跃 leg，迁移到另一 lane（`:119`
    提到迁移）需要完整的 quiesce、fd 转移、seq/ts/统计/路由快照迁移和全 epoch 等待；
    设计未定义迁移协议，直接迁移会导致 stale fd/UAF/乱序。首期应明确禁止活跃 leg 迁移。
  - 跨 lane 发送时源 lane 持有目标 leg 的路由/目标 socket 引用，目标 leg 拆腿必须先
     quiesce 所有源 lane（或包内 generation 校验 + 延迟回收），设计未覆盖。
- 修复建议：
  - 设计 `pair_route_add` 原子语义：由控制面先在目标 lane 预留两条 leg 的注册，全部校验
    通过后发布可路由状态（或先逐条加入为“未激活缓冲/丢弃”，配对完成后再开始转发）；
    任一失败则回滚已加入 leg 并恢复 legacy。定义配对完成前到达包的处理（建议丢弃并
    计数或 legacy 暂存，不上报错误）。
  - 首期冻结 lane 归属（创建时按负载选择一次），**禁止活跃 leg 跨 lane 迁移**；把
    `switch_media_leg.c` 的“迁移”改为明确的后续阶段与完整屏障协议，或删除。
  - 拆腿时同时撤销所有指向该 leg 的源 lane 路由/在途包引用，并把目标 leg 纳入全部相关
    lane 的 grace period 后再释放。

### SMC-11 — HIGH：RTP 改写语义、RTCP/DTMF/CNG/暂停/SSRC 状态归属与统计快照一致性未定义

- 证据：`redesign.md:72-81`（原地改 12 字节 RTP 头：输出 SSRC、seq/ts 偏移、PT/payload
  map、marker；统计/seq/ts 偏移 lane 本地更新）、`:93-94`（RTCP/DTMF 上报“如需要”）、
  `:100-106`（RTCP 生成/处理、超时读 last_rx/last_tx、session 只等控制/定时）、`:184`
  （RTCP/DTMF/丢包检测/超时归属待评审）。现有实现涉及 header 重写/规范化/统计/DTMF/
  RTCP 等大量逻辑：`src/switch_rtp.c:690-760`（handle_rfc2833）、`:9005-9130`
  （CNG/mute/pause/DTMF）、`:9560-9620`（`ts_normalize` 改写）、`:1871-1900`
  （stats/CDR）、`:8177-8233`（RTCP 报告解析）、`:3134-3137`/`check_rtcp_and_ice`
  （RTCP 发送）、`:7187-7220`（SSRC/payload 校验）。
- 触发/影响：
  - 仅说“改 12 字节头”不足以保持语义：RTP 头可能含 CSRC/extension/padding；PT 映射
    与 negotiated payload map 需一致；marker 位在丢包/暂停/CNG/DTMF 切换时语义敏感；
    SSRC 改写遇到对端 SSRC 变化/冲突、DTMF 使用独立 PT（`recv_te`）、CNG PT、muted/paused
    leg、break/DTMF 注入等场景需明确处理。错误会表现为媒体注入/串码/DTMF 误触发/丢包。
  - **状态归属冲突**：lane 改写并更新 seq/ts、统计；session 仍生成 RTCP SR/RR，需要
    准确的包数/字节数/NTP-RTP 映射和 SSRC/seq/ts offset；若统计数据从 lane 快照异步
    读取，可能出现 SR 与已发 RTP 不一致（RTP timestamp 跳跃/抖动计算错误），或读取撕裂。
  - **DTMF/RFC2833/CNG**：`:93-94` 写“如需要”上报，但首期 `switch_core_media`/bridge
    仍依赖 session 层 DTMF 事件、mute/CNG、媒体超时等。若 lane 直接转发 RFC2833 包又同时
    上报，或只上报不转发，会造成重复/丢失 DTMF、PBX 误判；会话线程的 DTMF 队列/事件
    唤醒也未定义（涉及 SMC-08 的 wakeup）。设计 line 184 将 RTCP/DTMF/超时归属列为
    待评审，首期必须冻结而非留空。
  - **回退/暂停/媒体 bug**：需要 lane 在收到控制变更（mute/pause/PT 变化/录音开始/回退
    条件）时保证数据包不丢失/不重复，且回退后 legacy 看到的 seq/ts/SSRC 状态连续。
  - **丢包检测/超时**：lane 观察到的丢包/乱序/重复/抖动与 legacy 统计口径需一致；
    `last_rx/last_tx` 快照若延迟，media timeout/max_missed 检测时序变化可能提前/延后
    挂机（可能被远端利用延长或误断）。
- 修复建议：
  - 在设计文档冻结首期 FAST_RELAY 的**精确包语义**：eligible 条件、哪些 PT（仅同 codec
    音频、排除 RFC2833/CNG/舒适噪声/DTMF/文本）、是否允许 CSRC/extension/padding（不支持
    则回退 legacy）、SSRC/seq/ts/marker 改写算法及回绕、payload map 切换规则、每类异常包
    的处理。
  - 明确状态归属：哪张状态表在 lane（seq/ts offset、计数、last_rx、SSRC 映射、丢包统计），
    哪张在 session（RTCP 生成/解析、DTMF 事件、CNG/mute/注入）；给出一致性快照协议
    （lane 批边界发布带 seq/版本号的快照，session 用原子读/seqlock 读取，保证 RTCP SR
    字段成对一致）。
  - 首期要么**明确 RFC2833/CNG 包不进入快路径（触发 quiesce 回退 legacy）**，要么定义
    lane 透明转发 + 受控事件的唯一语义并确保不重复/不丢失；DTMF 事件上报要限速且唤醒
    session 协议明确。
  - 定义状态切换（mute/pause/PT 变/媒体 bug/回退/挂机）时的包边界、序号连续性检查与
    统计交接规则；在 oracle 中加入 seq/ts/SSRC/marker/DTMF/RTCP 一致性对照。

### SMC-12 — HIGH：C 语言安全清单与错误路径/边界校验在设计文档中缺失

- 证据：`redesign.md:63-83`、`:115-133`（新增文件/配置草案）、`:157`（压力场景）。
  既有代码证明相关边界复杂：`src/switch_rtp.c:8177-8233`（RTCP 长度校验）、
  `:9000-9130`（短包/版本/DTMF/CNG 分支）、`src/switch_rtp_pump.c:380-410,
  632-647, 897-1006`（slot 索引/MSG_TRUNC/pollfd/失败清理）。
- 触发/影响（C 专项清单，设计需逐项给出约束与实现策略）：
  1. **数组越界/尺寸**：RTP header/CSRC/extension 解析、batch iovec 数组、pollfd 结果
     数组、TX 队列槽、stat snapshot 数组；所有外部长度/计数需在读取前校验并用无符号
     安全减法。
  2. **整数溢出/截断**：`recvmsg` 返回 ssize_t→size_t、`uint16_t seq`/`uint32_t ts`
     回绕、RTCP `(length*4)+4`、batch*stride/分配乘法、32/64 位计数器、`ssize_t` 与
     `size_t` 混用、`socklen_t` 截断；需检查乘法溢出与上界。
  3. **指针生命周期/NULL/未初始化**：leg/route/socket/snapshot/tap 指针的 RCU/ref 规则；
     分配失败与部分初始化 cleanup（pollset add 半成功、pipe/fd 创建失败、队列部分注册、
     lane 线程创建失败）；lane 不得解引用未初始化/已释放 session/channel 指针；所有
     输入指针与返回状态检查。
  4. **UB/对齐/别名**：从 packet pool 直接强转 RTP/RTCP 头结构的对齐与严格别名
     （用 `memcpy`/显式字节访问或确保对齐/may_alias/little-endian 处理）；原子对象
     必须用 C11 `_Atomic` 而非裸 `volatile`；避免 signed overflow、移位越界、未定义
     位域假设。
  5. **资源/锁泄漏**：fd（socket/poll/epoll/kqueue/self-pipe/eventfd）、内存 pool、
     锁/条件变量、线程在错误路径的释放；`switch_core_alloc` 失败会 assert（旧 MS-11），
     新数据面需使用可失败分配并回退 legacy；记录并限速错误日志。
  6. **format string/日志**：所有远端可控内容（host/SSRC/PT/包内容）只能作为参数，
     不得作为 format string；日志限速避免 flood 放大；避免在 lane 调用可能阻塞/重入
     session 的日志路径（`SWITCH_CHANNEL_SESSION_LOG` 可能访问 session/channel）。
  7. **配置输入**：`rtp-dataplane` 值、`threads`（0/负/超大/上限）、`batch`（0/负/超大/
     与 iovec 容量不符）、`slots` 需严格解析、范围限制与回退；配置 reload 语义必须
     原子发布或仅允许 init-time（旧 MS-12 已有未同步 reload 问题）。
  8. **畸形 SDP/mapping/fd/端口**：校验 remote/local sockaddr family/salen/port、拒绝
     0/非法端口与不匹配 socket 类型，IPC/控制命令校验参数长度与 magic/version。
- 修复建议：在设计中加入“C 安全与错误处理清单”章节，把上述每项绑定到接口约定
（输入上界、返回码、所有权、清理责任、可失败分配策略），并要求实现期 clang
`-Wall -Wextra -Wconversion`、ASAN/UBSAN/TSAN 与 fuzz 用例作为门禁。

### SMC-13 — MEDIUM：全局/ lane 生命周期、部分初始化失败、restart 与配置发布未定义

- 证据：`redesign.md:115-133`（新增核心模块与配置）、`:87-98`（lane 生命周期/注册）、
  `:124-130`（配置草案默认 off）。旧 pump 教训：`docs/review/security.md` RTP-PUMP-05、
  `docs/review/memory-safety.md` MS-05/MS-12，`src/switch_rtp_pump.c:724-895`
  （init 失败 cleanup、shutdown 不释放 pool 的进程生命周期保险）。
- 触发/影响：
  - `rtp-dataplane` 从 off 切到 relay/auto（配置 reload）时，现有会话的 eligibility 与
    状态机如何切换未定义；若 reload 线程直接写全局开关/参数，与 lane/session 读取构成
    数据竞争或半初始化；若自动启用，需所有会话安全迁移/回退。
  - 平台资源创建失败（epoll/kqueue 创建、self-pipe、eventfd、packet pool、lane 线程
    部分启动失败、pollset 注册失败）时的回滚顺序与 fd/内存/线程清理未定义，容易出现
    fd/线程泄漏或半启动 lane 访问已释放状态。
  - global shutdown 与活跃会话/在途控制命令/跨 lane 队列/延迟释放队列的先后关系未定义；
    若先销毁 lane/pool 而 session 线程后续调用 destroy/route_remove，会 UAF（旧 pump
    依赖进程级 pool 保留规避）。lane 意外退出/崩溃时 failover/隔离策略未定义。
- 修复建议：
  - 声明数据面配置为 init-time 或通过原子发布的不可变全局配置，reload 只影响新 leg
    并在设计中明确旧 leg 行为；提供 feature flag 回滚路径。
  - 写出 init/shutdown 状态机与错误注入清单：部分初始化按逆序回收，线程创建失败不留下
    半注册 pollset，shutdown 先停止新 leg/命令、排空或隔离在途引用、所有 session 退出后
    再释放；或沿用进程生命周期 pool + 显式 refcount/quarantine 保证迟到调用安全。
  - 定义 lane 死亡检测、leg 降级到 legacy/挂机与告警，测试中覆盖 init 失败、shutdown
    racing、重启（测试进程）场景。

### SMC-14 — MEDIUM：会话控制等待、定时器与 last_rx/last_tx 快照的同步/唤醒/时钟语义未定义

- 证据：`redesign.md:100-106`（session 不再每包 read，只等控制事件/定时；超时读取 lane
  统计快照里的 last_rx/last_tx）、`:93-94`。现有 bridge/read 循环依赖读超时/定时器
  触发媒体超时、RTCP、DTMF pacing、hangup：`src/switch_core_media.c:2803-2980`
  （`switch_core_media_read_frame`）、`src/switch_rtp.c:8689-8766`
  （max_missed/media timeout/check_timeout）、`:8958-8980`（break/超时）。
- 触发/影响：
  - 待机/静默对端场景下，若 session 只等控制事件且无周期定时器，media timeout/max_missed/
    RTCP SR 生成/DTMF 结束检测可能永不触发；若用定时器，周期（20ms/1s/5s）与旧语义差异
    需冻结，且定时器与事件队列的 check-then-wait 竞态可能导致 missing wakeup（见 SMC-08）。
  - 读取 lane 的 `last_rx/last_tx` 若无原子/seqlock 发布，会撕裂或读到旧值，超时判断
    抖动；使用 `switch_time_now()`（wall clock）而非单调时钟会受到 NTP 跳变影响（旧
    RTP-PUMP-08）；对端可用洪水/静默模式影响超时行为。
  - `switch_rtp_break`/channel hangup 等需立即唤醒 session 控制等待；若 break 仅设 flag
    而不通知等待点，session 可能延迟挂机直到定时器/5s。
- 修复建议：
  - 定义 session 控制等待原语（condition variable/eventfd + 单调时钟 deadline，事件
    计数/版本在锁下检查；所有 break/hangup/媒体事件都 signal），并在设计中标明静默对端
    的 housekeeping 周期及与 legacy 的时序对照。
  - `last_rx/last_tx` 等由 lane 按批发布为原子或 seqlock 快照，使用单调时钟
    `switch_micro_time_now()`；给出媒体超时/max_missed 在快路径与 legacy 下的等价性测试。

### SMC-15 — HIGH：基准/测试与安全验收缺口；现有硬判据无法证伪 UAF/竞争/死锁/资源耗尽

- 证据：`redesign.md:143-178`（基准口径、场景、硬判据；其中 `:176` 仅写“churn 无泄漏/
  UAF/死锁”）、`:180-189`（风险）、`:151-152`（链接真实 libfreeswitch/真实 socket）、
  `:157-160`（100/1000/5000 路，4s load + 10s idle，至少 5 次）。既有测试/bench 教训：
  `docs/review/memory-safety.md` MS-15（bench 未校验 `--legs`/calloc 空指针）、
  `docs/review/rtp-pump-followup/security-fd-review.md` F4（端口 TOCTOU/未验证 fd）、
  `docs/review/rtp-pump-followup/security-fd-l1-review-security-memory.md`（测试 NULL 解引用/
  cleanup 泄漏/fd 计数上限）。
- 触发/影响：
  - 硬判据只有功能 oracle、丢包/乱序/重复和“churn 无泄漏/UAF/死锁”，没有定义如何
    检测 UAF/数据竞争/死锁（无 ASAN/TSAN/UBSAN/Valgrind 门禁、无超时/看门狗、无 fd/RSS/
    泄漏基线、无精确统计/错误计数断言）；4s load + 10s idle × 5 次对 fd/内存/epoch 延迟
    回收泄漏覆盖不足，无法发现慢泄漏或低概率竞态。
  - 缺少安全/故障/攻击面测试：畸形 RTP/RTCP/STUN/DTLS 包与超长/短/零长/随机 fuzz 语料；
    伪造源地址注入/反射；单腿洪水与全局 pool 耗尽/饥饿；控制事件/控制邮箱风暴与队列满；
    fd 复用 ABA（快速 close/reopen 同 fd）；socket 创建/发送失败（EMFILE/ENOMEM/EAGAIN/
    ECONNREFUSED/partial send）错误注入；quiesce 超时/挂起/持续 flood 下 hangup；并发
    re-INVITE/PT 变/录音/DTMF/ICE/DTLS 与拆腿的 TSAN 压力。设计未列任何此类验收。
  - 基准 harness 风险：5000 路真实 socket/线程会触及 fd/端口/内存/softirq 上限；基准中
    端口探测-关闭-重绑 TOCTOU（旧评审 F4）、硬编码端口、未校验 CLI 范围/分配失败
    （MS-15）；“发送端 CPU 不计入 FS 进程”需明确计入软中断/内核收发/回环流量方式，否则
    10x 判据可被口径误差或噪声误判；测试不应使用生产配置/凭据或绑定公网地址；需要
    输出错误/drop/统计计数，避免“功能通过但实际回退 legacy”的假阳性（需断言确实走
    FAST_RELAY、无隐式 fallback）。
  - 设计未给出 oracle 对 RTP/RTCP/DTMF/SSRC/seq/ts/重传/乱序的精确比较方法，也未定义
    切换窗口（route_add/quiesce/回退）下的允许差异，可能与功能/安全验收冲突。
- 修复建议：
  - 把以下列入硬验收门禁：ASAN/LSAN/UBSAN + TSAN（或等价竞态检测）运行 attach/detach/
    quiesce/跨 lane/控制邮箱压力测试；每测试带超时/看门狗与 fd/内存净计数；失败即阻断。
  - 增加负向/攻击面测试矩阵：畸形与 fuzz 包语料（RTP/RTCP/SDP/PT map/短包/超长/零长）、
    伪造源地址/反射、flood+pool 耗尽、单 leg 饥饿、控制邮箱/事件风暴、fd 复用 ABA、
    sendmsg/recvmsg/socket 失败注入、quiesce 在持续 flood 下 bounded time、并发
    re-INVITE/hangup/录音/DTMF 压测；断言 drop 计数、无 hang、无崩溃、恢复 legacy 正确。
  - 基准 harness：严格校验 CLI 与分配失败；独立测试进程/命名空间与资源上限；避免 TOCTOU
    端口分配（预绑定或允许失败重试并清理）；明确 CPU 口径（含/不含内核 softirq、线程/
    lane/session 拆分、真实 socket vs loopback）；断言 FAST_RELAY 实际生效（lane 计数、
    session 无非控制唤醒）；延长 churn/soak 时长（分钟级）并检查 RSS/fd/epoch 队列稳定；
    禁止使用生产配置/凭据，绑定 loopback/私有地址。
  - 在硬判据中把“无泄漏/UAF/死锁”替换为可证伪的量化项：sanitizer 0 错误、无看门狗
    超时、fd/RSS 上限、drop/错误统计阈值、quiesce/teardown 最大延迟、legacy fallback
    次数上限。

### SMC-16 — LOW：日志/可观测性与“lane 不触碰 session 对象”约束需显式化

- 证据：`redesign.md:93-94`（控制事件上报）、`:101-106`；旧代码日志普遍通过
  `SWITCH_CHANNEL_SESSION_LOG(rtp_session->session)`（如 `src/switch_rtp.c:2591-2594,
  2641-2653`，`src/switch_rtp_pump.c:339-340`）并访问 session/channel。
- 触发/影响：lane 在 fast path 中若打印含 session/channel/远端字符串的日志，既可能在
  session 销毁/切换时 UAF，也可能因远端 flood 导致日志风暴/阻塞；错误字符串/远端数据
  作为 format string 会引入格式串漏洞；控制事件携带裸指针在 session 延迟消费时同样
  UAF。统计/错误计数若未按 leg 隔离，排障与验收无法判定 fallback 原因。
- 修复建议：规定 lane 日志仅使用 lane/leg 自有标识与限速器，禁止解引用 session/channel
  或将其作为格式串；控制事件只携带值（leg id/generation、包摘要、错误码），不携带
  session 指针；为每 leg 提供 drop/error/fallback 原因计数与快照接口（受 SMC-05 同步
  约束），并纳入基准/告警输出。

---

## 已确认的正面点（需在实现中保持）

1. 方向正确：同 codec relay 将媒体处理从 session 线程移出、按批收包、减少每包跨线程
   唤醒和固定 ring 大小（`redesign.md:26-31, 72-83`），与旧 pump 评审指出的主要开销
   一致。
2. 明确首期不覆盖转码/会议/IVR/录音/SRTP/DTLS/ICE/RTCP-MUX，并保留 legacy 回退
   （`redesign.md:36-41`），若 eligibility 与回退边界冻结，可缩小首期攻击面。
3. 设计已意识到 CWE-672 教训，提出 generation、quiesce、socket 接入前确认、refcount
   与 lane ack（`redesign.md:87-96`）——方向正确，但必须按上述 finding 具体化为可验证协议。
4. 明确旧假想基线不可用于验收、要求真实 libfreeswitch/真实 socket/功能 oracle
   （`redesign.md:33-34, 143-153`），值得坚持；需补安全/竞态/故障门禁（SMC-15）。

---

## 首期必须修改项（Phase 1 之前写入设计并冻结）

1. **SMC-01**：定义 fd/socket ownership 状态机、唯一 close 者、route_remove→ack→epoch
   barrier→close 顺序、fd token/generation 校验（含 fd ABA/kqueue stale event）、重复/
   非法 fd 拒绝与超时 quarantine 策略。
2. **SMC-02 + SMC-06**：修正跨 lane 队列模型（SPSC 拓扑/MPSC 选择），写死 C11 原子与
   release/acquire/批发布/唤醒协议、32/64 位回绕与 2 的幂、队列满 drop；定义 packet
   buffer pool 所有权/EAGAIN/部分发送/MSG_TRUNC/超长零长处理、per-leg 配额与分配失败降级。
3. **SMC-03 + SMC-08**：冻结 route_add/remove/quiesce/generation 状态机与命令
   ack/timeout/cancel/stale 检查；持续 flood 下的有限排空与线性化点；无锁/有界控制邮箱
   与事件队列、锁序（lane 不进 session 锁）、防优先级反转/防饿死、事件唤醒协议；teardown
   永不无超时等待且能隔离/继续挂机。
4. **SMC-04 + SMC-05**：二选一并写死内存回收（建议每 lane 批级 epoch/RCU + 不可变快照 +
   延迟释放，leg/route/snapshot 独立于 session pool）；列出每个跨线程字段的 owner/
   writer/reader/同步原语，明确原子/RCU/lane-local 分类，禁止 session 直接写 lane 字段；
   统计/last_rx/last_tx 的 seqlock/原子快照与单调时钟。
5. **SMC-07 + SMC-12**：定义 RX 解析校验顺序、源地址/ICE/端口校验、STUN/DTLS/RTCP/DTMF/
   未知流量分类与回退/丢弃/限速规则；补齐 C 安全清单（越界/溢出/UB/对齐/别名/NULL/
   cleanup/format string/配置与 fd/端口校验）与可失败分配/错误处理契约。
6. **SMC-10 + SMC-11 + SMC-14**：冻结配对 route_add 原子性与失败回滚、首期禁止活跃 leg
   迁移；冻结 RTP 头改写/SSRC/seq/ts/marker/PT/CSRC/extension/padding 语义与 RTCP/DTMF/
   CNG/mute/pause/断连/统计交接规则（首期不明确支持则回退 legacy）；定义 session 控制
   等待的唤醒/定时/超时等价协议。
7. **SMC-15**：把 ASAN/UBSAN/TSAN（或等价竞态检测）、超时看门狗、fd/RSS/泄漏基线、畸形/
   flood/伪造源/fd 复用 ABA/故障注入/并发 churn 测试与 FAST_RELAY 生效断言加入首期硬
   验收；修正基准 harness 的 CLI/分配/端口 TOCTOU/CPU 口径与隔离问题。
8. **SMC-09（阶段 3 前）**：录音 tap 必须移出 lane 到独立有界 sink，禁止 lane 内文件/
   编码阻塞与无界缓冲；tap 列表生命周期走 RCU/控制邮箱并纳入 teardown 验证。

---
*评审方法：文档逐条对照仓库既有 RTP/媒体/媒体 bug/生命周期实现与历史评审结论；静态分析，
未编译、未运行测试、未修改任何设计文档或源代码。*

---

## 第二轮复核（v2）

复核对象：`docs/review/media-dataplane/redesign.md` v2（287 行，2026-12-15；基线 `831329c032`）。
只读复核，未修改设计或源码。下列 `§/行号` 均指 v2 文档行号。

### 更新 Verdict

**ACCEPT WITH CHANGES** —— 首轮五个 BLOCKER 的核心方向均已被 v2 实质处理（同 lane-only 消除
跨 lane 队列、fd 所有权状态机、pair 原子切换/同步 quiesce、单写者字段表、受控快照/事件队列、
首期严格 eligibility 与安全门禁）；**无遗留 BLOCKER**。但仍有 **2 项 HIGH（R2-01 RTCP 发送/
socket 所有权、R2-02 关键控制命令与 ack 的可靠交付）**及若干部分关闭项必须在阶段 1 编码前
写入设计并冻结；否则仍可能在实现中引入 stale fd/死锁/等待丢失。阶段 2 跨 lane、阶段 3 tap
须按 v2 要求另行评审。

### SMC-01..SMC-16 逐条状态

| ID | 状态 | 复核结论与残余 |
|---|---|---|
| SMC-01 | **部分关闭** | §4:102-113 已定义 `SOCKET_SESSION_OWNED ↔ SOCKET_LANE_OWNED`（经 `QUIESCING`）、唯一所有者读写/关闭、session 发起、lane ack 后切换、close 前移除 pollset/排空引用/失效 generation；§3.2:61-62 事件带 `(leg*, generation)` 并校验。残余：①事件必须在**解引用 leg 前**仅用指针值+generation 对照 lane fd 表校验（kqueue 已返回的用户缓冲事件/同一轮 poll 事件与 control 命令的处理顺序需写死）；②仍未明确校验非法/重复 fd（`rtp_fd == rtcp_fd`、非 UDP、family 与地址不匹配、属于他 leg），仅 §10:274-275 泛列 checklist；③close 失败/ack 超时后的 quarantine 规则未具体化（见 R2-05）。 |
| SMC-02 | **已关闭** | §3.1:53-56 明确首期 fast relay 仅同 lane bridge pair，无法同 lane 整 pair legacy；首期无跨 lane SPSC/MPSC 队列、无活跃 leg 迁移；阶段 2 跨 lane 需单独评审 MPMC/每连接队列与内存序（:56）。原“每 lane SPSC 多生产者”矛盾消除。 |
| SMC-03 | **部分关闭** | §3.3:94-100 已定义 pair 原子切换/失败整体回滚、状态机 `LEGACY→FAST_RELAY→QUIESCING→LEGACY/FALLBACK/CLOSING`、route_add/remove 为 lane 邮箱原子事务（停新 RX 派发→排空/策略处理在途与 TX→发布快照→ack；session 收到 ack 才恢复 legacy 读/关闭/替换 fd）、旧 ack generation 拒绝、session/lane 不互等锁、flood 下须有超时/强制丢弃策略。残余：①“定义 quiesce 超时/强制丢弃策略”仍是待办而未给出具体值/行为（超时后是丢弃/接受 gap/隔离 leg/继续挂机，lane 无响应时 handle/所有权如何处置）；②generation 的位宽、递增时机、比较对象未写；③控制命令内存生命周期/取消后回收未写（见 R2-02/R2-05）。 |
| SMC-04 | **部分关闭** | §4:109-113 已将 route/leg 交由 lane 独占创建/更新/释放，session 只持不透明 handle+generation；控制面串行 lane 邮箱、首期不做热路径 RCU 指针发布、无跨 lane 引用；控制事件只带值拷贝、不携带 session/channel 指针；释放路径 session 删 handle→lane 移除 pollfd/引用→ack→释放。残余：①“lane 独占创建/更新/释放”与释放路径末步“session 释放”对象归属矛盾（释放的是 handle 还是 leg/route？）；`switch_rtp_t` 位于 session pool 而 lane 在 FAST_RELAY 访问其 lane-owned 字段，需明确 leg 独立分配/引用或 session destroy 严格在 ack 之后；②lane 对 `switch_rtp_t` 的访问范围与 session 读取（如 `switch_rtp_ready`）并发关系未细化；③stale 事件/指针校验顺序同上（见 R2-03）。 |
| SMC-05 | **部分关闭** | §3.2:77-81 单写者（FAST_RELAY 期间 RTP socket、seq/ts/SSRC/marker、发送/DTMF/CN 仅 lane 写；session 禁止写）；§4:114-120 给出 lane-owned/session-owned/只读共享字段表并要求实现前补全；§5.3:160-162 统计用 seqlock/双缓冲、禁止并发写 shared stats；§3.3/§4 明确 lane 不取 session 锁。残余：①seqlock/双缓冲的 C11 原子内存序、读者重试、64 位对齐/撕裂规则未具体写；②**RTCP 发送路径与 socket 所有权冲突**（session 生成 SR/RR，但 FAST_RELAY 时 socket 属 lane；§5.3 未明确必须经 §5.4 `tx_ctl` 或 RTCP fd 仍由 session 拥有；现有 `check_rtcp_and_ice`/`switch_rtp_ping` 直接 sendto，`src/switch_rtp.c:3105-3106, 3134-3137`，见 R2-01）；③session 仍可能在 FAST_RELAY 调用 `switch_rtp_ready`、`switch_rtp_get_stats`、`switch_rtp_ping`、flag/地址 setter 等，需给出全部禁止/改造清单；④字段表仅有类目，精确字段与 false-sharing 布局须落文。 |
| SMC-06 | **部分关闭** | §3.2:72-81 明确 lane packet pool、每包零拷贝、sendto 非阻塞；EINTR/EAGAIN/ENOBUFS 不推进 seq/发送统计，只计 drop+限速日志/控制错误，不重试不阻塞；§6:181-188 pool 固定大小、MTU 2048、耗尽丢弃计数、per-lane quota/fairness；§10:271-272 覆盖 pool 耗尽/EAGAIN/ENOBUFS。残余：①未提 `MSG_TRUNC`/超长 datagram 策略：2048 buffer 下 >2048 包会被静默截断（旧 RTP-PUMP-03/MS-07 教训），必须 `MSG_TRUNC` 检丢+计数或限制/大 buffer 回退；②`recvmmsg`（Linux >1）的 vlen 部分返回/错误/槽位与 buffer 生命周期未定义；③零长 UDP/短包解析行为（v2 只说 len≥12 丢弃，可接受但应列测试）；④零拷贝 sendto 同步完成后回收已明确，后续 send batching 需再评审（已写）。 |
| SMC-07 | **部分关闭** | §2.1:22-38 严格白名单并排除 DTMF/CN/ICE/STUN/DTLS/SRTP/RTCP-MUX/视频/文本/UDPTL/T38/passthru/events/AUTOADJ/自定义 bugs；§3.2:67-69 校验长度≥12、version==2、CC==0/X==0/P==0、PT/codec 匹配、注册时锁定源地址（漂移降级 legacy）；§5.1:138-139 明确防止 UDP 反射/媒体注入；§5.3:156-158 RTCP 事件队列有界、溢出策略（计数+控制错误/降级 legacy）且不静默丢 SR/RR/BYE；§5.4:173-175 有界优先级队列、值拷贝；§10:268-273 覆盖畸形/伪造源/未知 PT/截断等对抗。残余：①FAST_RELAY 在 RTP fd 上收到 STUN/DTLS/RTCP（非合法 PT）时的分类行为虽会被 version/PT 校验丢弃，但“未知 PT/PT 变化立即 quiesce 降级”无防抖/阈值，恶意或乱序单包可能反复触发控制面降级/升级（需限速/仅对合法协商变化触发）；②控制事件队列每 leg 配额/溢出策略细节未量化；③畸形 SDP/mapping 输入到 lane 的校验未在 §2.1/§5 明确（需显式拒绝并 legacy）。 |
| SMC-08 | **部分关闭** | §5.4:169-177 已定义 session→lane 有界 MPSC（每 lane 单消费者）、命令带 generation/sequence（route_add/remove、quiesce、tx_ctl、stats_snapshot、lane_stats）、poll 边界批处理、ack、取消/超时/错误码、邮箱满失败/降级；lane→session 每 session/leg 有界队列、优先级（RTCP/错误/统计/DTMF）、值拷贝+generation、无裸指针、溢出计数、eventfd/pipe 合并唤醒；lane 不阻塞 session 队列、session 不阻塞热路径；§4:111-112 不携带 session/channel 指针/不回调 session 锁。残余：①**关键命令/ack 可靠交付**：ack 走有界 lane→session 事件队列，若队列溢出丢弃（§5.4 只对事件说溢出计数，未保 ack），session 会永久等待；quiesce/route_remove 在邮箱满时“请求失败/降级”与“不得丢关键命令”需预留槽/独立高优先级控制通道或保证完成机制（见 R2-02）；②命令对象在 timeout/cancel 后何时可释放/取消协议未写；③session 等待唤醒的检查-等待/内存序协议未写（见 SMC-14）；④lane 轮询边界批处理在持续事件下对控制命令的延迟/配额未给数值，虽有每 fd 每轮包数上限（§6:188）。 |
| SMC-09 | **已关闭** | §2.2:44、§8:207-215：首期/阶段 2 所有 bugs/录音/检测/放音/会议/IVR 排除 eligibility，bug/录音 API 同步 quiesce 先降级再处理首包；阶段 3 明确独立 sink 线程/有界 batch 队列、非阻塞 lane、队列满计数/丢弃、不得在 lane 内写文件/编码，并要求冻结 legacy 等价契约与动态生命周期；未满足前长期 legacy。阶段 3 实现前仍需单独设计评审（符合 v2 分阶段）。 |
| SMC-10 | **已关闭** | §3.1:53-56 同 lane pair 一起接入，不能同 lane 整 pair legacy；§3.3:85-95 增加 pair 对象与 pair 原子切换，half-relay 不允许、失败整体回滚；首期禁止活跃 leg 迁移、不做跨 lane；§5.1:136-137 route_remove 快照交接。残余提示：pair 首次接入前 legacy 媒体流动期间的原子切换/在途包边界仍应在实现契约中写死（建议明确 session 停止读/legacy quiesce 是 route_add 前提），但不构成原 open 项。 |
| SMC-11 | **部分关闭** | §2.1 白名单冻结（PCMU/PCMA、固定 PT/ptime、无 CSRC/ext/pad/mux、无 DTMF/CN/hold/pause/mute/CF_BRIDGE_NOWRITE/CF_SUSPEND/接受 CNG、无 JB/PLC/自定义 bugs 等）；§3.2:70-73 与 §5.1:126-137 冻结 SSRC/seq/ts/marker/PT 改写、seq 仅成功 sendto 推进、失败不耗 seq、2^32 回绕、非法包丢弃不越界、route_remove 交接最后 seq/ts/ssrc/统计；§5.2 DTMF/CN 首期排除、阶段 2 lane 单写者；§5.3 RTCP 接收事件/会话定时器生成 SR/RR、SR 只统计成功 sendto、RR 可由 lane 维护或排除、BYE legacy、统计/超时/挂机原因映射、seqlock 快照。残余：①RTCP 发送/socket 所有权与 `tx_ctl` 衔接未明（R2-01）；②RR “若难以等价则把需要 RR 统计的流排除”仍是条件项，首期实现前必须冻结判定标准（建议先排除需要 RR 统计的流或明确 lane RR 算法）；③“未发送队列排空/丢弃规则明确”只是要求而非具体规则（当前同步 sendto 下无队列，若未来 batching 需补）；④`last_activity` 事件集/超时定时器 20ms/100ms 与 legacy 的精确等价尚需 oracle 冻结（已有 §10 要求）。 |
| SMC-12 | **部分关闭** | §10:274-275 已纳入完整 C 安全清单（输入长度/整数溢出/越界/对齐/严格别名/NULL/未初始化/错误路径清理/format string/配置与 fd/端口校验/pool 可失败分配）并要求入评审 checklist；§3.2 已有解析校验；§10 有 ASAN/UBSAN/TSAN+fuzz；§7 配置项与旧 pump 互斥；§3.1/§6 有 max-legs/quota。残余：①清单仅列主题，尚未落到每个接口的输入上界/返回码/所有权/清理责任/可失败分配契约（可在实现前私有头/契约文档落，但设计应引用该交付物）；②配置取值范围与 reload 语义未定义（`threads=auto|N` 的 N 上下限、batch=1 强制/回退、max-legs-per-lane 0/负/超大、`rtp-dataplane` 运行时改值）；③fd/端口/重复 fd/非 UDP/family 校验细节、部分初始化 cleanup 顺序仍未具体化；④C 清单中对 lane 日志路径（可能经由 session 日志宏）未设约束。 |
| SMC-13 | **部分关闭** | §4:113 有“错误/部分初始化有回滚路径”；§7:202-205 默认 off、与旧 `rtp-pump-*` 互斥校验、旧路径保留；§10:271 有“目标 lane 故障”测试项；§9 隔离运行。残余：①global/lane init/shutdown 状态机与声明：shutdown 时活跃会话/在途命令/跨队列引用如何排空或隔离、何时释放内存；②lane 意外退出/死亡检测、降级 legacy/挂机与重启；③配置 reload 是否 init-only/原子发布；④部分初始化回滚仅有原则，缺具体资源逆序回收/线程创建失败处理契约。 |
| SMC-14 | **部分关闭** | §3.3:88-91 定义 bridge pair 显式 FAST_RELAY 等待模式：统一 wait 接口（控制事件队列/定时器/会话消息/挂起/结束，带 deadline），保留 answer timeout/private event/消息解析/hangup/cause/bridge end/CDR/统计并定义等价清单与测试，两 session 不互等；§5.3:159-165 lane 维护 last_activity、固定周期（如 20ms/100ms）会话定时器检查超时/max_missed、seqlock/双缓冲快照、挂机原因映射、deadline；§5.4 eventfd/pipe 合并唤醒。残余：①session 等待的 check-then-wait/wakeup 协议仍未写死（队列锁/事件计数器/版本检查与 condvar/eventfd 的原子配对，防 missing wakeup）；②`switch_rtp_break`/channel hangup/控制错误如何立即唤醒该 wait（不依赖下一 tick）；③“如 20ms/100ms”仍未冻结具体周期/精度与 legacy 等价验收项（§10 有 oracle，但需含静默对端/media timeout/max_missed 精确时序测试）。 |
| SMC-15 | **部分关闭** | §9.1:219-234 已加路径证明（真实 libfreeswitch/session/bridge/switch_rtp、断言 FAST_RELAY+无会话读帧、发送端独立进程/CPU/pps 校验、动态端口绑定冲突检查、JSON/CSV/退出码、隔离运行/噪声无效）；§9.2 指标口径明确；§9.3:255-260 加平台校准门禁且用逐包/逐事件 oracle 替代粗略丢包判据；§10:264-273 列大量对抗用例、ASAN/UBSAN/TSAN+fuzz、negative eligibility、故障注入无 UAF/double-close/死锁/泄漏。残余：①缺少 **fd 复用 ABA**（快速 close/reopen 同 fd）与 **kqueue stale event** 的定向测试；②缺少控制邮箱满时的关键命令/ack 不丢失、lane→session 队列溢出时 ack 仍送达的测试；③quiesce 超时/lane 卡死/隔离后 hangup 继续、跨会话 shutdown 与在途命令测试；④4s load + 10s idle 仍偏短，需更长 churn/soak（分钟级）覆盖 epoch/延迟释放/慢泄漏；⑤畸形 SDP/mapping/配置 fuzz 与 bench harness CLI/分配失败/TOCTOU 回归未列（旧 MS-15/F4 风险）；⑥需明确 oracle 对 illegal 包与切换窗口的允许差异。 |
| SMC-16 | **部分关闭** | §4:111-112 控制事件只带值/拷贝、不带 session/channel 指针、不回调 session 锁；§5.4:173-175 值拷贝+generation、溢出计数可观测；§3.2:74-76 限速日志/控制错误；§5.3 有统计/错误计数。残余：①lane 日志实现路径未约束（禁止解引用 session/channel、禁止远端字符串作 format string、热路径限速器归属），虽然 format string 已进 §10 清单；②每 leg fallback/drop/error 原因计数与快照接口未像统计那样明确。 |

统计：已关闭 3 项（SMC-02、SMC-09、SMC-10）；部分关闭 13 项；
**未关闭 0 项**。原 BLOCKER 均已降级为部分关闭/已关闭；但残余中 R2-01/R2-02 仍为 HIGH，需在
阶段 1 前关闭。

### 第二轮新增/残余关键 finding

#### R2-01 — HIGH：FAST_RELAY 下 RTCP 生成/发送与 socket 所有权冲突未指定 `tx_ctl` 契约

- 证据：v2 §4:104-108（只有所有者可读/写/关闭 socket；QUIESCING 过渡）、§4:114-120（lane
  owned 的 `sock_input/sock_output` 与 session-owned 的“RTCP 定时与生成”）、§5.3:150-158
  （RTCP 接收由 lane 转发到会话控制事件队列；SR/RR 生成仍由会话线程固定定时器执行）、
  §5.4:169-171（邮箱含 `tx_ctl` 低频控制发送）。代码中 RTCP 发送直接依赖
  `rtcp_sock_output` 与 `sock_output`，并有 `check_rtcp_and_ice`/`switch_rtp_ping` 等从会话
  上下文发起路径（`src/switch_rtp.c:3105-3106, 3134-3137, 3675-3677, 5831-5836`）。
- 触发/影响：若会话线程在 FAST_RELAY 直接 `switch_socket_sendto(rtcp_sock_output, ...)` 生成
  SR/RR，而 RTCP socket 已归 lane 所有，违反唯一所有者状态机；若 RTCP fd 仍属 session，则
  lane 如何接收/转发 RTCP（§5.3 说 lane 转发 RTCP 接收）又需要 lane 读取 session socket，
  同样违反所有权。可能出现并发 send/close、stale fd、RTCP 丢失或会话绕过状态机。
- 修复建议：二选一并在 §4/§5.3 写死：
  1) 首期 **FAST_RELAY 期间 RTP 与 RTCP fd 均归 lane 所有**，会话生成 SR/RR 时只能通过
     §5.4 `tx_ctl` 命令提交已构建 RTCP 包（lane 校验 generation/所有权后发送并回 ack/错误
     计数）；`switch_rtp_ping`/`check_rtcp_and_ice` 等直发 API 在 FAST_RELAY 禁止或改走
     `tx_ctl`，RTCP 接收事件由 lane 投递；或
  2) 首期将 RTCP 流排除出 FAST_RELAY eligibility（仅纯 RTP 且 RTCP 禁用/关闭），明确
     eligibility 检查 `SWITCH_RTP_FLAG_ENABLE_RTCP`/RTCP socket；待阶段 2 再设计。
  同时更新 §4 ownership 表覆盖 `rtcp_sock_input/rtcp_sock_output`、`dtls` 指针与所有直接
  socket API 调用点清单。

#### R2-02 — HIGH：关键控制命令与 ack 的可靠交付/队列溢出/命令生命周期未闭合

- 证据：v2 §5.4:169-177（邮箱满 session 请求失败/降级，不得丢关键命令；ack 通过 lane→
  session 事件队列返回；事件队列有界、溢出策略）、§3.3:92-100（pair 拆除顺序：控制命令
  quiesce 双方→lane ack→双方退出 fast→正常 bridge 结束；quiesce 超时/强制丢弃策略待定义）、
  §4:109-113（释放/错误恢复路径）。
- 触发/影响：
  1. session 正在挂机/替换 socket 时若 `route_remove/quiesce` 遇到邮箱满，v2 允许“请求失败/
     降级”，但此时 lane 可能仍拥有 fd；session 不能安全 close/释放，挂机可能卡住或误走
     legacy 与 lane 并发读写；若改为必达，邮箱满时 session 阻塞又与“不阻塞”冲突。需预留
     关键命令槽/独立控制通道/优先级队列与明确失败后的状态（如保持 QUIESCING、等待/隔离、
     有界重试、绝不关闭仍被 lane 拥有的 fd）。
  2. 若 lane 的 ack 也走有界且可能溢出丢弃的 lane→session 事件队列，session 可能永久等待
     ack；同样 RTCP 溢出降级 control error 也在同一可能满的队列里。ack/完成通知必须走
     保证交付路径（每命令 waiter/condvar/完成槽，或事件队列保留 ack 槽且不因普通事件溢出
     丢弃），并带超时/取消后状态确认。
  3. 命令在 timeout/cancel 后 lane 是否仍可能访问其内存/指针（值拷贝是否含内嵌可变数据、
     谁释放）未定义；取消后旧 ack 需被 generation/sequence 丢弃且对象可安全回收。
- 修复建议：在 §5.4 明确：关键命令（quiesce/route_remove/close handshake）保留容量或
  独立高优先级通道/失败语义；ack 不经过可丢弃事件队列（per-command completion object
  带 refcount + 条件变量/完成事件，lane ack 时填充值并 signal；session 超时后通过
  generation 校验忽略迟到 ack，对象延迟回收直到 lane 确认不再访问）；普通 RTCP/统计事件
  可溢出丢弃并计数；给出队列容量、超时、取消、quarantine 的全部状态转换。

#### R2-03 — MEDIUM：leg/route 对象归属与 `switch_rtp_t` 池生命周期/校验顺序仍有歧义

- 证据：v2 §4:109-113（“由 lane 独占创建/更新/释放” vs 释放路径末尾“session 释放”）、
  §4:114-120（lane-owned 字段在 `switch_rtp_t` 内，只读共享 pool 生命周期）、§3.2:61-62
  （事件带 `leg*` 指针 + generation 校验）。
- 触发/影响：①若 leg/route 与 `switch_rtp_t` 同属 session pool，session 在 hangup/destroy
  销毁 pool 时 lane 仍可能处理自己队列中的旧事件/快照/字段访问，UAF；若 lane 独立释放，
  session 又持有 handle/generation，需明确谁 free 及何时 free。②事件仅说“校验 generation”，
  未规定在 `leg*` 解引用前先与 fd 表的当前 `(leg*, gen)` 比较（旧 leg 已 free 时只能比较
  指针值，绝不能解引用旧指针）。③未明确非法/重复 fd、非 UDP socket、family 不匹配在
  route_add 的拒绝与回滚。
- 修复建议：§4 写明分配/释放 owner：建议 leg/route 用独立 pool 由 lane 在 poll 边界安全
  点释放（或控制面在 grace/ack 后释放），session 只持 token/handle；`switch_rtp_t` 字段访问
  必须在 session 调用 `switch_rtp_destroy`/quiesce 前完成所有权交回；规定事件处理入口
  “先按 fd+token 比对 `(leg*, generation)`，匹配后才解引用 leg”；route_add 校验
  fd≥0、非重复、UDP、family/本地端口一致，失败整体回滚。

#### R2-04 — MEDIUM：超长/截断/零长 datagram 与 Linux `recvmmsg` 错误路径未定义

- 证据：v2 §3.2:63-69（默认单包 `recvmsg`，Linux 条件 `recvmmsg`；解析仅长度≥12 等）、
  §6:181-183（pool 块按 MTU 上限如 2048）、§10:268-273（畸形/截断/丢包注入，但未列
  MSG_TRUNC/recvmmsg 部分返回）。
- 触发/影响：MTU/缓冲 2048 而 UDP 可收更大包时，若不用 `recvmsg` 的 `MSG_TRUNC` 检测，会
  把截断包当作合法短 RTP 转发/统计（旧 RTP-PUMP-03/MS-07 同类问题）；`recvmmsg` 批处理
  返回 `vlen < 请求数`、单条 `msg_len`/`MSG_TRUNC`、EAGAIN/EINTR/错误码、部分成功时槽位
  回收与统计需定义；零长 UDP 包被解析为 len<12 丢弃应计数且不能卡 drain 循环。
- 修复建议：§3.2 明确：读取用 `recvmsg/recvmmsg` 并始终检查 `MSG_TRUNC`（超长丢弃计数，
  不计入成功/不转发）；定义最大支持 datagram（超过则回退 legacy 或丢弃）；`recvmmsg`
  逐条检查 `msg_len`/flags/错误，部分批处理逐条回收；零长/短包统一 drop+计数。

#### R2-05 — MEDIUM：quiesce 超时/隔离、generation 定义、lane/global shutdown、reload 与 lane 故障仍为原则而非契约

- 证据：v2 §3.3:98-100（“定义 quiesce 超时/强制丢弃策略”）、§4:104-113（generation 失效/
  释放路径/回滚路径原则）、§7:202-205（配置与旧 pump 互斥）、§10:271（目标 lane 故障测试）、
  §11（阶段划分）。
- 触发/影响：实现者可各自解释超时值、丢弃边界、隔离后 fd 归属；generation 若位宽/递增/
  复用不当会出现 ABA；lane 线程异常退出或 global shutdown 发生在活跃会话/命令/延迟释放
  时，缺少状态机易重演旧 pump MS-05/RTP-PUMP-05 的 UAF；配置 reload 若直接改全局开关会
  与 lane/session 竞态；这些均未在 v2 中冻结。
- 修复建议：在阶段 1 契约中写死数值/状态：quiesce deadline（如 ≤若干 ms 的强制丢弃 +
  计数 + 接受 seq gap 的显式规则）、超时后 leg 进入 QUARANTINED 的处置、generation 类型/
  位宽/递增与比较规则、global init/shutdown 顺序（先禁新 route_add→通知 session→排空/
  隔离在途→join/lane 释放→延迟释放）、lane 死亡检测与降级、配置 init-only 或原子发布
  与取值范围校验。

#### R2-06 — LOW：lane 日志与控制事件/可观测性约束细节

- 证据：v2 §3.2:74-76（限速日志/控制错误）、§4:111-112（事件值拷贝/无 session 指针）、
  §5.3:159-165（统计/挂机原因）、§10:274-275（format string 入清单）。
- 触发/影响：lane 日志若沿用 session 日志宏会解引用 session/channel（UAF/阻塞/锁）；
  远端可控内容进入 format string；每 leg fallback/drop/error 原因缺少细粒度计数会给验收
  和排障留下盲区（无法确认是否隐式 fallback）。
- 修复建议：规定 lane 日志仅用 leg id/generation/错误码与限速器，禁止 session 指针与
  远端字符串作格式串；控制事件仅值类型；补每 leg fallback 原因/drop/error 计数快照并纳入
  oracle/基准输出。

### 第二轮结论与阶段 1 前置项

**Verdict: ACCEPT WITH CHANGES**。v2 已消除首轮 5 个 BLOCKER 中的绝大部分设计级漏洞，
但阶段 1 编码前须先关闭以下残余（按优先级）：

1. **R2-01（HIGH）**：明确 FAST_RELAY 下 RTP/RTCP socket 所有权与 RTCP 生成/发送路径
   （推荐全部经 `tx_ctl` 由 lane 发送；或首期排除 RTCP 流），更新 ownership 表与直接
   socket API（`check_rtcp_and_ice`/`switch_rtp_ping` 等）清单。
2. **R2-02（HIGH）**：关键控制命令邮箱满/超时策略与 ack 的保证交付路径、命令对象
   cancel/timeout 后生命周期、generation 拒绝迟到 ack；不得经可丢弃事件队列送 ack。
3. **SMC-01/03/04/05 残余**：写死事件处理“先比对 `(fd, leg*, generation)` 再解引用”；
   leg/route 分配释放 owner 与独立 pool；`switch_rtp_t` 字段访问/禁止 API 清单；
   seqlock/双缓冲 C11 原子内存序；duplicate/invalid fd 校验；quiesce 超时/隔离数值与
   generation 位宽/语义。
4. **SMC-06/07/11/12/14 残余**：`MSG_TRUNC`/超长/`recvmmsg` 错误处理；未知 PT 触发降级的
   防抖/限速与 STUN/DTLS/RTCP-on-RTP 分类说明；RR 统计流“支持或排除”冻结、RTCP 交接规则
   具体化；C 清单落为每接口契约与配置范围/reload 语义；session wait 的检查-等待/唤醒与
   break/hangup 立即唤醒协议。
5. **SMC-13/15 残余**：global/lane shutdown、lane 失败、reload、部分初始化回滚状态机；
   补 fd 复用 ABA/kqueue stale event、队列满 ack、quiesce 超时/隔离、更长 soak 与畸形
   SDP/mapping/bench CLI 回归测试。

---

## 第三轮聚焦复审（v3）

复核对象：`docs/review/media-dataplane/redesign-v3.md`（197 行，2026-12-15；基线 `831329c032`；
声明为 v2 的契约收敛版，冲突以 v3 为准）。只读复核，未修改设计或源码。下列 `§/行号` 指 v3。

### 更新 Verdict

**ACCEPT WITH CHANGES** —— v3 已实质收敛首期范围（仅 `CF_PROXY_MEDIA` 同 codec、同族别名 fd、
同 lane pair、独立 RTCP socket、proxy_media legacy 唯一 oracle），关闭了 R2-01，基本关闭
R2-02，并把 fd 所有权状态机、pair 原子协调、quiesce 强制停止/快照交接、关键命令预留配额+
可靠 completion、RTCP `tx_ctl`、版本化快照、共享字段单写者、C 专项契约与阶段 0/1 门禁写实。
仍有 **2 项 HIGH 残余（R3-01 poll slot udata token/generation 校验缺口、R3-02 quiesce/关键
命令超时或入队失败时 fd 仍 LANE_OWNED 的处置）** 及若干 MEDIUM 残余；建议阶段 1 编码前在
设计/接口契约中关闭 R3-01、R3-02 并补测试清单。v3 的 owner 状态机与首期范围本身可接受。

### 逐条核对（SMC-01..16 + R2-01/R2-02）

| 项 | 状态 | 核对结论与残余 |
|---|---|---|
| SMC-01 | **部分关闭** | §5:115-139 已有 SESSION_OWNED↔LANE_OWNED（经 QUIESCING）、pair 事务、session ack 后才 close/replace、fd 表/pollset/close 先经 lane ack、fd ABA 新 generation 忽略旧事件；§2:44 逐包源校验；§5:127-131 明确 `MSG_DONTWAIT` 不改 socket blocking 选项、`sock_input==sock_output` 同族别名、rtcp fd 独立非别名、混合族走 legacy。残余：①**poll udata 仅 32-bit slot index（或 token）**，若不含 generation，事件处理无法从事件本身校验旧 generation（见 R3-01）；②quiesce/remove ack 超时或关键命令无法入队时，session 对仍 LANE_OWNED 的 fd 如何处置未定义（见 R3-02）；③非法/重复 fd（非 UDP、family 不符、rtcp fd == rtp fd）在 pair_add 的显式拒绝/测试仍未写（§5:129 仅语义要求）；④seqlock/generation/slot active 的 C11 原子序见 R3-03。 |
| SMC-02 | **已关闭** | 首期仅同 lane pair，无跨 lane 队列/活跃迁移；跨 lane 属阶段 2 另行评审（§1、§5:136-139、§8）。 |
| SMC-03 | **部分关闭** | §5:115-126 已冻结 pair 协调器 A 唯一发起（B 经 channel message 请求 A）、pair_add 双 leg 原子注册、pair_quiesce/remove 停新 RX 派发/处理当前 poll 批/停 TX/发布快照、ack 超时固定建议 50ms（配置 10–200ms）后强制停止、丢弃本批在途包计 `quiesce_drops`、仍发布快照并 ack、session 收 ack 后才 close/replace/恢复 legacy、seq gap 记录并在 legacy 按快照续接。残余：①lane 卡死/心跳失效时无法执行 50ms 强制停止/ack，session 超时/cancel 后的状态迁移与 fd/leg 隔离未定义（R3-02）；②A 协调器自身挂机/阻塞时 B 的请求与双方同时挂机的仲裁路径未写；③失败入队关键命令（quiesce/remove）与“请求立即失败/走 legacy”的冲突处理（R3-02）。 |
| SMC-04 | **部分关闭** | §5:132-139 已改为 lane pool 持有 leg/route、仅 lane 邮箱事务创建/释放、session handle=`(lane,slot,generation)`、拆腿 ack+引用归零后释放、不采用热路径 RCU、跨线程仅 mailbox/事件/seqlock 值拷贝、无 session/channel 指针、lane 不取 session 锁。残余：①poll slot 复用与 udata 旧事件校验依赖“无 pollset 事件/无 in-flight 才复用”但未写死如何确认、与当前 poll result 批/control mailbox 的处理顺序（R3-01）；②32-bit generation/slot 回绕语义（2^32 次 add/remove 后 ABA）未定义；③lane pool 全局/关机生命周期与 session 迟到 handle 清理（R3-06/SMC-13）。 |
| SMC-05 | **部分关闭** | §2:46-51 单写者冻结（lane 独占 RTP socket 读写、seq/ts/SSRC、marker、RTP stats、RTCP fd poll、RTCP 发送触发；session 只读快照，RTCP 经 `tx_ctl`）；§4:85-108 补 fd ownership 字段（`rtcp_sock_input/output`、`rtcp_from_addr`、`rtcp_frame`、`stats.rtcp`、`rtcp_interval`、`rtcp_last_sent`）、明确 RTCP 生成/发送委托契约、统计快照 schema 与 seqlock、禁止并发写 shared stats；§2:49-51 `route_remove` 快照回交字段表。残余：①精确的 `switch_rtp_t` 字段 ownership 表需落到私有头/契约文档（v3 仅述类目与部分字段）；②FAST_RELAY 下禁止/改道的 session API 清单未列（`switch_rtp_ready`/`get_stats`/`switch_rtp_ping`/`check_rtcp_and_ice`/`switch_rtp_break`/flag/地址 setter 等，需保证不会直写 lane-owned 字段或 socket）；③seqlock/generation 的 C11 原子内存序与 32/64 位撕裂规则未写（R3-03）。R2-01 的 RTCP socket/`tx_ctl` 契约在此已具体化，见下。 |
| SMC-06 | **部分关闭** | §2:35-43 冻结严格校验：version==2、CC/X/P==0、PT 固定、payload len 必须等于固定帧长（20ms=160B）否则丢弃计数、源地址逐包校验、`sendto(MSG_DONTWAIT)` 失败不阻塞/不重试、seq 按 legacy proxy 预递增不回滚、不虚增 `tx_packets`/`octet_count`、错误限速日志；§5:122-126 quiesce 丢弃计数。残余（LOW/MEDIUM）：①未明确 `MSG_TRUNC`/超长 datagram 检测与分类：2048 缓冲下 >2048 包会被截断，虽随后会被 payload len 校验丢弃计数，但应按 `MSG_TRUNC` 显式计入 oversize/截断而非混入长度错误，且保证不静默截断；②零长/短包计数的统一策略与测试；③若保留 v2 的 Linux `recvmmsg` batch（v3 未提，若以 v3 为准则首期单包 `recvfrom/recvmsg`），需补 vlen 部分返回/单条 msg_len/MSG_TRUNC/错误/槽位回收契约；④source sockaddr 只取实际 family 大小与 `socklen`/`salen` 校验需在接口契约明确。 |
| SMC-07 | **部分关闭** | §1:15-27 + §3:57-74 严格默认 deny eligibility（仅 proxy_media 同 codec、同族别名、无 DTMF/CN/RTCP-MUX/passthru/events/AVPF/ICE/STUN/DTLS/SRTP/视频/文本/T38/UDPTL/bugs/hold/pause/mute/early media 等）；§2:35-44 畸形包全部安全丢弃计数（明确接受与 legacy 的安全差异）；§2:44 注册锁 peer+逐包源校验防反射/注入；§4:87-88 RTCP 独立有界高优先级队列，溢出计 `rtcp_event_drops` 并触发 pair 降级、不静默丢 SR/RR/BYE；§5:146 限速日志/无 session 指针。残余：①“任何 PT 变化/未知 PT → quiesce 降级”无防抖/阈值，对端或 stray 包可触发控制面反复降级/重入（需限定为已协商变化或加限速/滞回，或明确接受该行为）；②RTCP 队列溢出后“触发 pair 降级”的可靠通知路径需定义（溢出时同队列可能已满，见 R3-04）；③STUN/DTLS/RTCP-on-RTP 的分类/计数名称建议显式列出（当前由 version/PT/len 校验隐含）；④畸形 SDP/payload map 的负向用例与入口校验在 §3 仅列 `cur_payload_map/pt/recv_pt/read_impl`，需在 stage1 测试/契约中明确拒绝畸形 mapping 走 legacy。 |
| SMC-08 | **部分关闭** | §5:140-145 控制邮箱：session→lane 有界 MPSC、按类型有界、**关键命令（pair_add/quiesce/tx_ctl/remove）保留专用配额 + 独立可靠 completion 队列（不经过可溢出事件队列）**、session 等待 ack 有 timeout/cancel、迟到 ack 按 generation/sequence 拒绝清理、邮箱满立即失败/走 legacy、不丢关键命令不死锁；lane→session 事件分离 RTCP（高优先级、有界/溢出降级）、错误/统计可合并丢弃、值拷贝无 session 指针、不阻塞 lane；§4:98-100 溢出策略显式。残余：①关键命令“立即失败/走 legacy”在 pair 已 LANE_OWNED 时与 fd 所有权冲突（R3-02）；②cancel/timeout 后命令对象内存生命周期（谁可释放、lane 是否已复制）仅“清理”泛述；③lane 处理控制邮箱的调度优先级/批处理频率未写死（v2 有 poll 边界批处理/每 fd 包数上限，v3 未重述；需保证 flood 下 50ms quiesce 可达成）；④session 等待的 check-then-wait 唤醒协议见 SMC-14；⑤事件队列分离的 RTCP 溢出升级为 pair 降级通知路径（R3-04）。 |
| SMC-09 | **已关闭（首期）** | §1/§3 明确首期排除所有 bugs/录音/检测/会议/IVR；§3:78-81 bug/录音/媒体 API 同步 quiesce、首包前降级；§8:195-196 阶段 3 独立异步录音 tap 另评审。建议在 v3 中显式继承 v2 §8 的“独立 sink 线程/有界不阻塞 lane/不得 lane 内写文件编码/等价契约”约束，避免收敛稿丢失细节。 |
| SMC-10 | **已关闭** | §5:115-121 A 协调器唯一发起 pair route_add/remove/rebuild、B 请求 A、pair_add 双 leg 一起注册 ack 后才 FAST_RELAY、失败整体回滚、无 half-relay；首期无迁移/跨 lane；§2:49-51 交接快照。残余仅 A 协调器失效/双方同时挂机仲裁（归入 R3-02/SMC-03）。 |
| SMC-11 | **部分关闭** | §1:9-14 冻结首期仅 `CF_PROXY_MEDIA` 同 codec，唯一 oracle 为真实 proxy_media legacy；§2 表逐字段冻结 version/CC/X/P/PT/payload len/SSRC/seq（发送前递增失败不回滚）/timestamp 原样/marker 原样/发送失败/源校验；§2:49-51 `route_remove` 快照回交完整；§4:89-97 SR 来自版本化快照（只计成功 sendto 的 pc/oc/ts，经可靠 `tx_ctl` 发送）、RR 由 lane 按原始入向头+单调时钟维护并逐字段 oracle 对照 legacy、BYE 保持 legacy 无动作；§4:98-108 事件/last_activity/挂机原因/统计 schema/禁止并发写 shared stats；§4:109-111 无固定 tick、deadline 等待。残余：①RTCP 队列溢出触发降级的可靠通知与队列容量/可靠-有界张力（R3-04）；②seqlock 快照字段的原子内存序/版本一致读取需写死（R3-03）；③`last_activity` 与 media_timeout/max_missed 的精确 legacy 对齐仍需 oracle 用例冻结（已有方向）。 |
| SMC-12 | **部分关闭** | §5:150-153 已给出具体 C 专项契约：长度/偏移校验、`size_t` 溢出（`bytes+header<=slot cap`）、对齐/严格别名避免（memcpy）、无未初始化/signed overflow/移位 UB、错误路径释放、可失败分配检查、固定 format string、fd/端口/配置校验、结构体显式 padding/cache-line 对齐、ASAN/UBSAN/TSAN+畸形包 fuzz。残余：①**缺 C11 原子/内存序要求**（seqlock 版本计数/slot active/generation/event queue head-tail/唤醒的 release-acquire 语义与 32 位平台 64-bit 对齐/撕裂，见 R3-03）；②配置具体范围/默认值校验（threads 0/负/上限、quiesce timeout 10–200ms 边界、max-legs、batch 等）与 reload 原子发布规则未逐项列值；③重复 fd/非 UDP/family/端口 0 等显式拒绝契约与负向测试归入 SMC-01/R3-06。 |
| SMC-13 | **部分关闭** | §5:146-149 新增每 lane heartbeat/epoch、控制协调器检测无响应/错误超限→标记 leg pair fault→尝试 session 安全 hangup/fallback；config reload 只影响新 call（已有 FAST_RELAY 保持到 quiesce 或运维显式 drain）、stats reset 使用 epoch 并清空快照。残余：①global/lane init/shutdown 顺序（如何等活跃 pair/在途命令/延迟释放队列，何时销毁 lane pool，部分初始化失败回滚）仍未写；②heartbeat 检测超时/失败后的具体状态转换（如何不 close LANE_OWNED fd、如何把 leg 置故障并保证 session 可挂机，与 R3-02 合并）；③运维 drain 接口与 reload 字段的原子发布/范围校验未细化。 |
| SMC-14 | **部分关闭** | §6:155-168 冻结 FAST_RELAY 等待模型：等待控制事件（hangup/transfer/re-INVITE/UNBRIDGE/bridge 消息/channel 状态/private event/kill signal）与下一 deadline 定时器（RTCP/timeout/bridge 结束）；统一经 session channel signal/控制 eventfd/pipe 唤醒；不依赖 20ms 读帧循环；给出等价清单（hangup/双挂/结束/CDR/统计/answer timeout/lead frames/transfer/rebridge/hold/private event/channel event/execute_on_* 等）；§4:109-111 deadline 调度与空闲 CPU 目标。残余：①缺失 **check-then-wait 原子协议**：事件队列/定时器检查与等待之间必须通过锁/event counter/sequence + condvar/eventfd 的正确先后与 release-acquire 保证，否则仍可能 missing wakeup（尤其控制事件与 deadline 同时到达）；②`switch_rtp_break`/channel hangup/kill signal 的立即唤醒路径需明确不依赖下一 deadline；③静默对端/media_timeout/max_missed 的最大检查延迟与精确 oracle 用例需在阶段 1 冻结。 |
| SMC-15 | **部分关闭** | §7:170-186 已有 Stage0 实测、三基线+平台物理下界+校准建议/Owner 确认门禁、harness 冻结路径/真实 core/session/bridge/switch_rtp/UDP peer/路径证明/独立 sender 进程/JSON 字段；阶段 1 要求同 JSON 字段与 100/500 calls 矩阵复测，并新增 sendto 失败/畸形包/负向 eligibility/并发路由 oracle；§5:131 提 fd ABA 测试，§5:153 ASAN/UBSAN/TSAN+畸形包 fuzz。残余：①仍缺 stage1 门禁用例：poll slot 复用/kqueue stale event/generation 回绕、quiesce 50ms 超时强制停止与快照续接/seq gap、ack timeout/cancel/迟到 ack、关键命令邮箱满/独立 completion、RTCP 事件队列溢出→pair 降级可靠通知、lane 心跳无响应/挂起；②长 churn/soak（分钟级）与 fd/RSS/延迟释放泄漏基线未写；③畸形 SDP/mapping/配置与 harness CLI/分配失败/TOCTOU 回归需纳入；④v3 仅 100/500 calls 矩阵，5000 legs 仅外推（已知，需 Linux/新面验证）。 |
| SMC-16 | **部分关闭** | §5:146-148 lane 日志限速且不引用 session/channel 指针、每 lane heartbeat/epoch、错误计数超限故障标记；§4:87/98/106-108 有 `rtcp_event_drops`、`quiesce_drops`、tx_drops/错包/last_rx/tx 等可观测计数；§5:152 format string 固定。残余（LOW）：每 leg fallback 原因/drop/error 计数 schema 未像 stats 那样列全（建议纳入快照 schema 供验收判定无隐式 fallback）；lane 日志限速器/输出路径的具体归属与热路径非阻塞约束可再明确。 |
| **R2-01** | **已关闭（设计层）** | §1:15-18 冻结独立非 mux RTCP socket：lane poll RTCP fd、收包交会话、会话定时生成 SR/RR 经关键 `tx_ctl` 由 lane 发送、lane 维护入向 RR 原始统计与 SR 快照；§2:46-48 单写者声明 RTCP fd poll/发送触发仅 lane 写、session 不直接写、RTCP 生成委托 `tx_ctl`；§4:85-97 ownership 表补 RTCP 字段并明确 SR 只统计成功 sendto；§5:91-92/140-142 `tx_ctl` 为预留关键命令且走可靠 completion；§1/§3 排除 RTCP-MUX/passthru/events/AVPF。残余实现约束：需在阶段 1 将所有直发 RTCP/ICE API（如 `check_rtcp_and_ice`/`switch_rtp_ping`/`switch_rtp_break` 等）在 FAST_RELAY 禁止或改走 `tx_ctl`，并加 negative 测试（归入 SMC-05/SMC-15）。 |
| **R2-02** | **部分关闭** | §5:140-143 已明确关键命令（pair_add/quiesce/tx_ctl/remove）保留专用配额 + 独立可靠 completion 队列（不经可溢出事件队列）、session 等待 ack 有 timeout/cancel、迟到 ack 按 generation/sequence 拒绝并清理、邮箱满立即失败/走 legacy、不丢关键命令、不死锁；§4:91-92/§5:92 `tx_ctl` 明确不走可溢出事件队列。残余：①关键命令入队失败/ack 超时且 lane 不响应时，session 不得在 LANE_OWNED 下 close/replace/释放 fd 或复用 slot，必须进入明确故障隔离/DRAIN/QUARANTINE 状态并保证挂机，当前未写（R3-02）；②cancel 后完成对象/命令内存生命周期与释放所有者仍泛化；③关键命令在 mailbox 内的优先级/调度与 flood 下 50ms 保障需写死（R3-02/R3-06）。 |

统计：SMC 已关闭 3 项（SMC-02、SMC-09、SMC-10）；部分关闭 13 项（SMC-01、03、04、05、
06、07、08、11、12、13、14、15、16）；未关闭 0 项。R2-01 设计层已关闭；R2-02 部分关闭。

### 第三轮残余 finding（R3）

#### R3-01 — HIGH：poll slot udata 仅 32-bit slot index 不能验证事件 generation；需 token 含 generation 或严格隔离复用

- 证据：v3 §5:132-134（“epoll/kqueue udata 只存 **32-bit slot index（或 token）**，不存
  `leg*`；lane 用 slot→leg 表，事件处理先校验 slot active + generation 匹配，再解引用；
  slot 在无 pollset 事件/无 in-flight 后才复用”）、§5:130-131（fd 复用需新 generation，
  旧 generation 事件忽略）、§5:135-139（generation per slot、handle=(lane,slot,gen)）。
- 触发/影响：若 udata 实际只存 slot index，则事件本身不带 generation；两代 leg 复用同一
  slot 后，旧事件到达时读取 slot 当前 active+新 generation 会“校验通过”，直接解引用新
  leg 或把旧 fd 数据喂给新 leg（fd 复用 ABA/UAF）。依赖“slot 在无 pollset 事件/无 in-flight
  才复用”但未定义：①如何确认无事件（epoll 当前 result 数组批、kqueue 已复制到用户缓冲的
  event、level-triggered 边沿/水平事件、EV_DELETE/epoll_ctl DEL 后的 drain）；②当前 poll
  批次事件与 control mailbox（pair_quiesce/remove）的处理先后；③同一个 slot 跨 32-bit
  token 的 wrap。
- 修复建议：把 `slot_index + generation`（或单调扩容的 token，高/低位划分）直接编码进
  epoll `data.ptr`/kqueue `udata` 的 64-bit 值，事件处理先比对“事件携带的 slot+gen”与
  slot 表的 active/gen 完全一致才解引用；quiesce/remove 时先处理/丢弃当前 result 批内
  事件，再 `epoll_ctl DEL`/`EV_DELETE` 并对 slot 做延迟复用（至少跨过一个 poll 迭代/
  确认无 pending event），或对旧 gen 事件显式丢弃计数。定义 32-bit generation wrap 策略
  （建议 64-bit 或 wrap 时 quarantine slot），并新增“同 slot/fd 复用 + 旧事件”定向测试。

#### R3-02 — HIGH：ack 超时/lane 无响应/关键命令入队失败时，fd 仍 LANE_OWNED 的处置与挂机保证缺失

- 证据：v3 §5:122-126（lane 内部 50ms 强制停止丢弃/发布快照/ack）、§5:140-143（session
  等待 ack 有 timeout/cancel；邮箱满 session 请求立即失败/走 legacy）、§5:146-148（lane
  heartbeat；协调器检测无响应→标记 pair 故障→“尝试由 session 安全 hangup/fallback”）、
  §5:115-118（pair 协调器 A 唯一发起，B 经 channel message 请求 A）。
- 触发/影响：若 lane 线程卡死/未及时处理邮箱，或关键命令（quiesce/remove）因队列异常
  无法入队/超时，session 侧的 timeout/cancel 不能假定 fd 已交回；若此时 close/replace/
  释放 `switch_rtp_t`/复用 slot 会与仍可能运行的 lane 发生 stale fd/UAF；若不 close，
  则必须保证挂机能完成且 fd/内存被隔离/追踪。另：A 协调器自身挂机/阻塞时，B 的请求
  与双方同时挂机的最终状态迁移未定义，可能卡住 bridge 结束。v3 仅有 heartbeat“尝试安全
  hangup/fallback”原则，缺状态与 fd/内存所有权规则。
- 修复建议：在 §5 定义 `CONFIRM_TIMEOUT/LANE_FAULT/QUARANTINED` 状态与规则：session
  ack 超时/关键命令失败时**禁止** close/replace/free 仍 LANE_OWNED 的 fd、slot、len/
  route/handle；保留/隔离所有权并标记 pair fault，由 supervisor（非 lane 阻塞路径）或
  session 直接走挂机/channel hangup（不依赖 lane 回复，媒体停止）；fd 仅在进程退出或
  确认 lane 已停止/排空后回收（否则有上限泄漏并告警）。规定 pair 协调器失效时 B 侧
  超时接管/直接触发挂机或由 lane 侧 pair 状态机将 pair 标记 LOST 的仲裁；增加“lane
  卡死/quiesce 命令失败/双方同时挂机”的故障注入测试。

#### R3-03 — MEDIUM：共享字段/快照/生成号缺少 C11 原子与内存序契约；session API 改造清单未列

- 证据：v3 §2:46-51（单写者字段），§4:106-108（seqlock 统计快照），§5:135-139
  （32-bit generation/slot active、事件/邮箱发布），§5:150-153（C 专项契约未提原子/
  memory order/compiler barrier）。v2 曾有“共享 `switch_rtp_t` 字段 ownership 表写入私有
  头/文档”的要求，v3 仅保留部分字段描述。
- 触发/影响：seqlock 版本号、slot active/generation、邮箱 head/tail、事件计数器若使用
  普通读写/volatile，存在数据竞争（C11 UB、编译器重排、TSAN 报错）或读到半更新快照；
  32-bit 平台 64-bit 快照字段可能撕裂；session 线程若在 FAST_RELAY 调用未列出的
  `switch_rtp_ready`/`get_stats`/`ping`/`check_rtcp_and_ice`/`break`/flag/地址 setter/
  destroy 等 API 直接读写 lane-owned 字段或 socket，仍会破坏单写者与所有权状态机。
- 修复建议：§5/C 契约补：所有跨线程共享标量/索引/版本必须 C11 `_Atomic`（明确
  relaxed/acquire/release/seq_cst）、64 位字段对齐与无撕裂读取、seqlock 读者重试与写者
  屏障、事件/mailbox head/tail 批发布语义、slot active/gen 原子读写；私有头列出完整
  字段 ownership 表并标注对齐/只读共享字段；列出 FAST_RELAY 期间 session 可调用 API
  白名单与其余 API 的禁止/改道（RTCP `tx_ctl`、统计快照、destroy 前置 quiesce），并
  补 TSAN 双线程读写用例。

#### R3-04 — MEDIUM：RTCP 事件队列溢出触发 pair 降级的可靠通知/容量语义未闭合

- 证据：v3 §4:85-88（RTCP 进独立高优先级有界队列，容量可配置，溢出计 `rtcp_event_drops`
  并触发 leg/pair 降级 legacy，不静默丢 SR/RR/BYE）、§4:98-100（RTCP 高优先级、可靠/
  有界触发降级；错误/统计可合并丢弃；事件带 `(slot,generation)` 值拷贝无 session 指针）、
  §5:144-145（RTCP 队列溢出触发 pair 降级 legacy 而非静默丢，控制事件不阻塞 lane）。
- 触发/影响：溢出发生在 lane→session 的 RTCP 队列时，若“触发降级”的 control event 也
  走同一已满/可溢出队列，session/协调器可能收不到降级请求，leg 继续 FAST_RELAY 并继续
  丢 RTCP；若 RTCP 队列被定义为“可靠”，则在 session 卡住时 lane 可能不得不阻塞/无处
  存放，违反 lane 不阻塞，需要明确丢弃/降级状态保存位置（如 lane/leg 持久 fault flag +
  reliable control/completion 或 heartbeat 错误计数，session 轮询/被独立通知）。“高优先级
  可靠/有界”两者张力需以容量+溢出后必达的降级信令解决。此外 RTCP 转发需要更新
  `rtcp_from_addr`/`rtcp_recv_msg` 等，事件值拷贝需包含原始 sockaddr/RTCP 字节上限与
  截断策略（非裸指针），v3 只说值拷贝 `(slot,generation)`，payload 形式未定义。
- 修复建议：写明 RTCP 队列容量/溢出计数与**必达的降级信号**（lane 在 leg/pair 状态中
  置 DOWNGRADE_REQUIRED，或走不可溢出的关键 completion/专用高优先级通道通知协调器；
  协调器随后发 pair_quiesce）；明确 RTCP 事件最大携带字节/源 sockaddr 值拷贝布局与
  截断丢弃计数；补“灌满 RTCP 队列→必定降级 legacy 且无死锁/无静默 SR/RR/BYE 丢失”测试。

#### R3-05 — MEDIUM/LOW：datagram 边界/截断与 RTCP/tx_ctl 输入校验细节

- 证据：v3 §2:35-44（严格 table，含 payload len 固定帧长；但未提 `MSG_TRUNC`/超长/
  零长 datagram 计数分类）、§4:91-92（tx_ctl 传 RTCP 包由 lane 发送）、§5:150-153（C
  契约）。
- 触发/影响：2048 buffer 下超长 UDP 若未使用 `MSG_TRUNC` 检测会被截断后按 payload len
  丢弃（安全但分类/统计不准确，且若未来调整 payload 白名单可能误收截断包）；tx_ctl 从
  session 传入的 RTCP 包长度/内容需在 lane 发送前校验上限（≤ slot cap）并拒绝畸形命令，
  避免信任 session/控制面输入造成越界；零长包需稳定丢弃计数。
- 修复建议：§2/C 契约补：`recvfrom/recvmsg` 检查 `MSG_TRUNC`，超长/截断单独计数并按
  策略丢弃（支持最大 datagram 上限）；零长/短包统一 drop 计数；`tx_ctl` 校验包长上界、
  类型/权限（仅 RTCP/允许通道）与 generation，失败返回错误码并计数；若保留 Linux
  `recvmmsg`（v2）须补部分批/单条长度/MGS_TRUNC/错误处理契约（否则明确首期不用）。

#### R3-06 — MEDIUM：运行期降级触发入口覆盖/竞态、lane/global shutdown 与阶段 1 测试缺口

- 证据：v3 §2/§3:76-81 列运行期降级触发（re-INVITE/PT/codec/ptime/族/端口、hold/pause/
  mute、transfer/rebridge、hangup、bug 增删、telephony_event/cng_pt、set_remote_address、
  DTMF/注入、channel flags/messages/state、RTCP 设置），§3:57-74 eligibility 含 AUTOADJ
  清除后重评一次，§5:146-149 heartbeat/reload 仅新 call，§7:183-186 stage1 复测项。
  对比 v2 §10 的对抗用例清单，v3 的 stage1 测试门禁未逐项重述。
- 触发/影响：①eligibility 检查与 pair_add 之间若无协调器锁/单线程串行，channel 线程/
  信令线程可在 check 与 pair_add 之间改变 flags/收包/bridge 状态，导致不满足条件仍进入
  FAST_RELAY（half/错误状态）；AUTOADJ 清除后“重新评估一次”的触发点/并发未定义。
  ②global/lane init-shutdown 顺序与 lane pool 销毁、部分初始化回滚、运维 drain 未写，
  可能迟到 session handle/命令访问已销毁 lane。③测试若不含 quiesce timeout/ack cancel/
  slot 复用/RTCP 溢出降级/心跳无响应/长 soak，R3-01..04 无法被阶段 1 门禁捕获。
- 修复建议：规定 pair_add 前在协调器线程/锁下完成最终 eligibility 快照并冻结（或由 lane
  pair_add 事务重新校验后原子激活），所有 runtime 触发统一经协调器串行降级；补齐
  global/lane shutdown 状态机（禁新 pair_add→停新命令→通知/隔离在途→lane join/释放
  →session handle 失效）、部分初始化逆序清理、drain 接口；阶段 1 测试门禁补 R3-01~04
  对应定向用例、fx/畸形 SDP-mapping、分钟级 churn/soak 与 fd/RSS 泄漏基线。

### 第三轮结论与阶段 1 前置项

**Verdict: ACCEPT WITH CHANGES**。v3 已关闭 SMC-02/09/10 与 R2-01，显著收敛 SMC-03/05/11/12/
13/15/16 与 R2-02；首期范围与单一 legacy oracle 的可验证性良好。阶段 1 编码前须完成：

1. **R3-01（HIGH）**：poll 事件 token/udata 必须携带可校验的 slot+generation（或等价延迟
   复用/事件隔离协议），定义 epoll/kqueue 旧事件 drain 与处理顺序、32-bit 回绕/64-bit
   建议及定向测试。
2. **R3-02（HIGH）**：定义 ack 超时/关键命令入队失败/lane 无响应/pair 协调器失效时
   LANE_OWNED fd 与 slot/leg 的隔离与挂机状态（禁止在未确认前 close/replace/free；可
   泄漏/隔离并告警、保证挂机），统一 heartbeat/故障监督与后续回收。
3. **R3-03（MEDIUM）**：补 C11 原子/内存序与 seqlock/generation/邮箱/事件发布契约；
   私有头落完整字段 ownership 表与 FAST_RELAY 禁止 session API 清单；TSAN 用例。
4. **R3-04（MEDIUM）**：RTCP 队列溢出触发降级必须经不可溢出的可靠状态/通知路径，明确
   队列容量、RTCP 事件 payload 值拷贝（字节+sockaddr）与截断/丢弃策略及测试。
5. **R3-05/R3-06（MEDIUM/LOW）**：`MSG_TRUNC`/超长/零长与 `tx_ctl` 输入校验；pair_add
   与 eligibility 的原子/最终冻结、global/lane shutdown/回滚/drain；阶段 1 定向测试与
   长 soak/泄漏基线、畸形 SDP/mapping/配置回归。

---

## 第四轮聚焦复审（v4）

复核对象：`docs/review/media-dataplane/redesign-v4.md`（566 行，2026-12-15；基线 `831329c032`；
优先级 v4 > v3 > v2）。只读复核，未修改设计或源码。下列 `§/行号` 均指 v4 文档行号。

### 更新 Verdict

**ACCEPT WITH CHANGES** —— v4 已把 R3-01 的 `slot+generation` token、复用/退役顺序与
generation wrap，R3-02 的 QUARANTINE/延迟回收/挂机保证，R3-03 的 C11 原子/内存序/API
白名单/字段 ownership 表，R3-04 的 RTCP 有界池/持久 `DOWNGRADE_REQUIRED`/值拷贝，R3-05 的
`MSG_TRUNC`/短包/零长/tx_ctl 校验，R3-06 的最终 eligibility 冻结/shutdown 状态机/drain/
负向测试门禁写入设计；SMC-02/09/10 与 R2-01 维持关闭，无遗留 BLOCKER。但复审发现
**4 项新 HIGH**（token 不能区分同 leg 的 RTP/RTCP fd、seqlock 非原子字段违反 C11 与 TSAN
门禁、lane 写入 per-session 可靠 fault bit/eventfd 的跨对象生命周期未定义、shutdown 后
迟到 session handle 访问已释放 lane pool 的 UAF 风险）以及 4 项 MEDIUM、2 项 LOW；
其中 S4-01/S4-02/S4-03/S4-07 必须在阶段 1 编码前关闭，否则会直接导致事件误派发、
TSAN 失败、session/fd UAF 或 shutdown UAF。

### 逐项关闭状态

| 项 | 状态 | v4 核对结论与残余 |
|---|---|---|
| R3-01 | **部分关闭** | §6.5:358-373 已写死 `((uint64_t)generation<<32)\|slot_index`、state/generation 双重校验、poll loop 固定 5 步顺序、RETIRED 保留一个 poll 迭代、32-bit wrap→DRAINING 与 debug hook、epoll/kqueue 旧事件丢弃；§6.5:374-376 补非法/重复/非 UDP/族/端口/他 lane fd 拒绝与 `pair_add_rejects`。残余：①token 只有 slot+generation，**没有 fd 角色位**，而同一 leg 可注册 RTP fd 与独立 RTCP fd，epoll `data.u64` 不返回触发 fd，lane 无法判定事件属于哪个 fd（S4-01）；②未明写每次 RESERVED/ACTIVE 分配必须递增 generation（只由 wrap 文本隐含）。 |
| R3-02 | **部分关闭** | §6.4:336-349 已定义入队失败/ack 超时/heartbeat 超时/lane fault 时禁止 close/replace/free、进入 `LANE_FAULT_QUARANTINED`、引用移交 quarantine registry、不依赖 lane 的 channel hangup、Supervisor heartbeat/fault 检测、仅在 lane 停止或释放 ack 后回收、迟到 ack 只回收不复活；§6.1:299-304 补 B 侧 coordinator lease 超时接管与双挂机幂等。残余：①对**所有**关键命令入队失败/50ms ack 超时一刀切 quarantine+立即挂机，lane 仅短暂繁忙或 key ring 64 槽瞬时满也会触发错误挂机与 fd 滞留（S4-05）；②drain/quarantine 与关键环容量、以及被隔离 pair 在 lane 恢复后仍继续转发的 lane 侧停止条件未写（S4-06）；③shutdown 后 handle 查找安全（S4-07）；④可靠 fault bit 写入 session 内存的对象生命周期（S4-03）。 |
| R3-03 | **部分关闭** | §6.6:380-415 已补 MPSC ring sequence、关键环保留配额、refcounted completion/迟到 ack、`pending_bits`+eventfd check-then-wait、C11 `_Atomic`/对齐/32-bit 关闭 fast path、seqlock 伪码、私有头 ownership 表与 FAST_RELAY API 允许/禁止清单；§1.3:49-58 给配置范围，§6.5 给 fd 校验。残余：①seqlock 写字段明确“非原子”而读者并发读，违反 C11 data race 规则且必被 TSAN 报错，与同段“所有跨线程共享必须 `_Atomic`”矛盾（S4-02）；②API 白名单仍是类目级+“等”，未落到符号级可测试表（S4-09）；③seqlock 读者“最多 4 次后重读”未定义重试耗尽时不得返回撕裂值的兜底语义（并入 S4-02）。 |
| R3-04 | **部分关闭** | §4.2:193-203 已定义每 leg 4/池 256×2048B、事件值拷贝（slot/gen/sockaddr/原始字节/解析字段，无裸指针）、溢出计 `rtcp_event_drops`、持久 `DOWNGRADE_REQUIRED`+reason、可靠通知通道+eventfd 唤醒+关键 completion/心跳快照兜底、FIFO 交付与溢出注入测试。残余：lane 如何安全写 per-session `_Atomic reliable_fault_bits` 并触发 session eventfd/pipe 的**所有权与生命周期**未定义（session 无指针入 lane、session destroy/quarantine 后 lane 仍持引用风险，S4-03）；“心跳快照”具体观察者与 schema 字段未列（并入 S4-03/S4-10）。 |
| R3-05 | **部分关闭（仅 LOW 残余）** | §3:123-126、148-152 已补 `MSG_TRUNC`/len>2048→`oversize_drops`、零长/短包→`short_drops`、源 sockaddr family 长度比较与 `msg_namelen` 校验、`recvmmsg` 逐条 `msg_len`/`msg_flags & MSG_TRUNC`/error 与 batch 上限、不 loop 到 EAGAIN；§4.1:189 要求 lane 校验 tx_ctl 包长/RTCP header/type/generation/目标 fd。残余 LOW：tx_ctl 长度上界/RTCP length 字段完整性/拒绝 RTP fd、`MSG_TRUNC` 作为入参还是 `msg_flags` 的平台语义、recvmmsg 部分批出错时继续/终止与槽位回收未钉死（S4-10）。 |
| R3-06 | **部分关闭** | §1.2、§2.9:109-112、§6:277-316 已冻结永久 legacy、所有 runtime 触发经 coordinator 串行、coordinator 锁下最终 eligibility 快照 + lane pair_add 再校验不可变字段、失败整体回滚；§6.4:350-354 补 UNINIT→INIT→RUNNING→DRAINING→STOPPED、部分初始化逆序清理、DRAINING 禁新 pair、reload 只影响新 call、drain API 幂等；§8.3:540-546 补 negative/failure 矩阵。残余：①drain 全部 pair 与 64 槽关键环冲突、lane 侧 quarantined pair 自停未写（S4-06）；②pool 释放后迟到 handle 的查找 UAF（S4-07）；③§8.3 缺 shutdown/部分初始化回滚/drain 幂等/迟到 handle/重复 fd 显式门禁，§8.4:555 声称 v2 I/O 条款显式列于 §6.1/§8 但正文未见（S4-10）。 |
| R2-01 | **已关闭（设计层）** | RTCP 独立 fd poll/会话生成经关键 `tx_ctl`/lane 独占写/快照只读/首期排除 MUX/passthru/event 规则在 §1、§2.4、§4.1、§6.6 完整；残余 tx_ctl 细节归 R3-05/S4-10。 |
| R2-02 | **部分关闭** | §6.6:380-391 已定义关键命令专用有界环、MPSC 原子序、completion 引用计数与 cancel/迟到 ack 规则；但“关键环满返回 BUSY”与 §6.4“入队失败即 quarantine/hangup”的组合、以及 50ms ack 超时阈值与 500ms fault 超时阈值未区分（S4-05）；drain 容量/调度（S4-06/S4-08）。 |
| SMC-01 | **部分关闭** | fd 所有权状态机、QUARANTINE、fd 校验均已写；残余 token fd 角色（S4-01）与可靠 fault bit 生命周期（S4-03）。 |
| SMC-02 | **已关闭** | 首期仅同 lane pair，无跨 lane 队列/迁移；阶段 2 另行评审。 |
| SMC-03 | **部分关闭** | pair quiesce/强制停止/快照续接/协调器接管/双挂机已闭；残余瞬时 ack 超时→quarantine（S4-05）、drain/关键环（S4-06）、flood 下 per-fd 配额未数值化（S4-08）。 |
| SMC-04 | **部分关闭** | slot 表/token/复用协议已写；残余同 leg 多 fd 事件区分（S4-01）、shutdown 后 handle 查找（S4-07）、generation 每次分配递增未明写。 |
| SMC-05 | **部分关闭** | ownership 字段表已承诺落私有头、API 类别已列；残余 seqlock C11 UB（S4-02）、符号级白名单（S4-09）。 |
| SMC-06 | **部分关闭（仅 LOW）** | RTP 分类表/quiesce drop/seq 语义/send 非阻塞/缓冲边界已闭；残余 MSG_TRUNC 平台/recvmmsg 细节（S4-10）。 |
| SMC-07 | **部分关闭（仅 LOW）** | 默认 deny eligibility、PT 3 包/100ms 降级、payload len 立即降级、RTCP 溢出必达降级已闭；STUN/DTLS/RTCP-on-RTP 的显式分类/计数名仍未列出（按 version/PT/frame_len 安全丢弃即可，建议补计数名）。 |
| SMC-08 | **部分关闭** | 分离队列/保留配额/可靠 completion/唤醒协议已写；残余关键环满与 quarantine 冲突（S4-05）、drain 容量（S4-06）、控制命令在 flood 批末尾处理无包数上界（S4-08）。 |
| SMC-09 | **已关闭（首期）** | 首期继续排除 bugs/tap/录音；阶段 3 另评。 |
| SMC-10 | **已关闭** | A 唯一发起、pair 原子注册、失败整体回滚、B lease 接管、幂等 remove。 |
| SMC-11 | **部分关闭** | RTCP oracle/SR/RR/事件/快照 schema 已冻结；残余 seqlock 安全（S4-02）、media_timeout 快照滞后（S4-04）、reliable fault bit 生命周期（S4-03）。 |
| SMC-12 | **部分关闭** | C11 原子/对齐/32-bit 关闭/配置范围/fd 校验/ASAN/UBSAN/TSAN 已列；残余 seqlock 非原子字段（S4-02）。 |
| SMC-13 | **部分关闭** | init/shutdown/drain/rollback/reload 状态机已写；残余 drain 容量与 lane 侧停止（S4-06）、迟到 handle UAF（S4-07）。 |
| SMC-14 | **部分关闭** | 等待源/等价事件/check-then-wait 协议已写；残余 media_timeout 依赖 10ms 快照导致误挂机（S4-04）；eventfd 计数排空顺序/condvar 互斥配对建议钉死（并入 S4-10 LOW）。 |
| SMC-15 | **部分关闭** | §8.3 负向/故障/溢出/ABA/wrap/soak 矩阵大幅补齐；残余缺 shutdown/rollback/drain/迟到 handle/重复 fd/API 白名单负向门禁与 soak 时长/fd-RSS 基线阈值（S4-10）。 |
| SMC-16 | **部分关闭（仅 LOW）** | 统计 schema 含 drop/`downgrade_reason`/限速日志；残余 per-leg fallback 原因/`DOWNGRADE_REQUIRED`/可靠 fault bit 未进 §5.3 schema 全列，lane 日志 sink 归属仍略泛。 |

统计：SMC 已关闭 4 项（SMC-02、09、10、及阶段 3 外置项已明）；其余 12 项部分关闭；
R2-01 已关闭（设计层），R2-02 部分关闭；R3-01..06 均部分关闭（其中 R3-05 仅 LOW 残余）。

### 第四轮残余 finding（S4）

#### S4-01 — HIGH：poll token 只含 slot+generation，无法区分同一 leg 的 RTP fd 与 RTCP fd（epoll 无 fd 回传）

- 证据：v4 §6.5:358-363（`token = ((uint64_t)generation << 32) | slot_index`，事件仅校验
  slot state/generation 即解引用）、§4.1:22、186-189（lane poll `rtcp_sock_input`，RTCP
  fd 与 RTP fd 独立，`rtcp_sock_input/output` 可同可异）、§2.4:92-97（要求
  `rtcp_sock_input != sock_input`、`rtcp_sock_output` 独立）、§6.5:374-376（pair_add
  校验 RTCP fd 非 RTP 别名）。
- 触发/影响：一个 leg 至少注册 RTP fd（alias 输入输出）与 RTCP 输入 fd，二者挂同一
  slot+generation。epoll 使用 `data.u64` 后 `epoll_wait` **不返回 fd**，事件中只有
  token；kenel 也无法区分该事件来自 RTP fd 还是 RTCP fd。lane 无法正确选择 recv 目标
  （可能对 RTP fd 走 RTCP 解析、对 RTCP fd 走 RTP 解析），也无法做“事件 fd 角色与当前
  注册角色一致”的校验；kqueue 虽可从 `ident` 得到 fd，但两平台语义分叉。若实现退化为
  “两种 fd 共用 token 后按可读性猜测/先读一个”，同一 leg 两 fd 同时可读时会丢 RTCP 或
  破坏 RTP 统计/降级判定，且无法用 token 识别 fd 被关闭/复用后的旧角色事件。
- 修复建议：在 64-bit token 中显式编码 fd 角色（例如 `generation:29 | role:3 |
  slot:16/32`，role 至少区分 RTP_INOUT、RTCP_INPUT；或在 fd 表为每个注册 fd 分配独立
  slot token 并指向 leg slot），事件处理校验 role 处于当前 leg 活跃注册集合、fd 属于
  该 role 且与注册表一致后再解引用/recv；epoll 与 kqueue 统一从 token 取 role（kqueue
  可做交叉断言 `ident == fd_for_role`，不匹配则计入 `stale_event_drops`）。补“RTP 与
  RTCP 同时可读/同时到达 epoll 批次”的定向测试与 kqueue `ident` 一致性测试。同时在
  §6.5 明写每次 RESERVED/ACTIVE 分配必须递增 generation。

#### S4-02 — HIGH：seqlock 使用非原子字段并发读写违反 C11 data race 规则，且与“必须 _Atomic”及 TSAN 门禁自相矛盾

- 证据：v4 §6.6:398-403（“所有跨线程共享控制变量/指针/索引/计数版本必须是 C11
  `_Atomic`”，但紧接着“seqlock 写者：`ver` 奇数（acq_rel）→写字段（**非原子**但单写者）
  →release 偶数，读者 acquire 读 ver/retry/acquire fence 校验”）、§5.3:244-265（双缓冲
  seqlock 发布统计快照，读者“最多 4 次后重读，永不读半更新字段”）、§6.6:415（TSAN 覆盖
  双线程读写）。
- 触发/影响：读者在写者更新字段期间可以读取正在被写入的非原子字段（随后才发现 ver
  改变并重试），在 C11 内存模型下这就是 data race → 未定义行为，TSAN 必然报告，无法通过
  本设计自己的 TSAN 门禁；编译器/硬件重排或 64-bit 撕裂即使在 ver 校验前读到也不会被
  追回（对 `error_log`/`loss[]` 等复合字段尤甚）。此外读者“最多 4 次后重读”没有说明
  4 次不稳定后的返回语义（若直接返回当前副本即可能返回半更新数据）。
- 修复建议：二选一并写入契约：①快照字段全部声明为 `_Atomic` 标量/`_Atomic` 定长数组，
  写者用 `relaxed` store 写字段，`ver` 用奇数 `release`/`acq_rel`、偶数 `release`
  发布，读者两次 `acquire` 读 `ver` 并在中间用 `relaxed` load 读字段，循环直到一致
  （不设上限或上限后返回“快照过期”错误，绝不返回未校验副本）；或②真正的无竞争双缓冲：
  写者只写当前未发布 buffer，`atomic_store_release` 发布 buffer 索引；读者
  `atomic_load_acquire` 取索引后只读该 buffer，且写者发布前通过 reader 计数/三缓冲
  确认不会覆盖读者正在读的 buffer（同样要求 `_Atomic` 同步，或读者复制到本地副本后再
  校验版本）。补 TSAN 双线程用例与 `error_log`/数组字段一致性断言。

#### S4-03 — HIGH：lane 向 per-session `_Atomic reliable_fault_bits` 与 eventfd/pipe 写入/唤醒的跨对象所有权与生命周期未定义（UAF/stale fd 风险）

- 证据：v4 §4.2:197-202（溢出时置 leg/pair `DOWNGRADE_REQUIRED`，并通过 “per-session
  `_Atomic reliable_fault_bits` + eventfd/pipe 唤醒”通知，还出现在关键 completion 与
  心跳快照）、§4.1:190-196（事件值拷贝“无裸指针”）、§6.1:299-304（B 可作 acting
  coordinator、双方可能先后/同时挂机）、§6.4:339-342（quarantine 时 session destroy
  只丢 session 侧引用、对象延迟释放）。
- 触发/影响：lane 需要写 session 侧的原子变量并触发该 session 的 eventfd/pipe，但设计
  没有定义 lane 如何引用该对象。若 lane/leg 持有 session 指针或 eventfd fd：
  ①session 挂机/销毁后（尤其在 quarantine，session 可先释放而 leg/rtp 延迟释放）lane
  迟到的 RTCP 溢出或 fault 通知会写已释放内存（UAF）；②eventfd/pipe 已在 session
  teardown 关闭，fd 号被新连接复用，lane `write()` 会唤醒错误对象或写坏新 fd（CWE-672
  stale fd），或在关闭后得到 EBADF 被吞；③若改为仅写 lane-owned leg bit，谁唤醒
  coordinator/session、以及 A/B 两侧是否都收到/由 supervisor 转发又未定义，可能退化为
  静默不降级。该风险与 v3 明确“事件/令牌值拷贝无 session 指针”方向直接冲突。
- 修复建议：定义独立的 refcounted wake/fault 对象（例如
  `media_plane_wake_t { _Atomic uint32_t fault_bits; int eventfd; ... }`），其生命周期
  由 session 与 lane leg/pair 共同持有引用：pair_add 时 session 将对象注册进 lane 的
  wake 表（lane 只存 opaque handle/index，不存 session 指针），pair_remove ack 或
  quarantine 回收完成后才释放引用并关闭 eventfd；lane 置 bit 时只通过 wake 表句柄
  安全访问（lane 在 pair active 期间持有引用，故 session 销毁不会使对象失效）；关闭
  eventfd 只由最后引用者执行。明确 A 与 B（或 coordinator/supervisor）哪个/哪些 wake
  对象被通知，以及“心跳快照”的读者、字段名与轮询/唤醒路径；补
  session 先销毁+迟到溢出/迟到 ack / eventfd fd 复用负向测试。

#### S4-04 — MEDIUM：`media_timeout` 判定依赖 ≤10ms 周期快照，快照滞后会在合法流量仍在到达时误判超时挂机

- 证据：v4 §5.1:211-228（lane 维护 `last_activity_ns`，但仅在 §5.3:263-265 的“控制命令
  边界/每 10ms deadline/心跳”发布进 seqlock 快照；session 到期时读**快照**确认
  `now - last_activity_ns >= timeout` 并挂机；同时要求检查延迟 ≤10ms、测试时间 ±10ms）、
  §5.3:256-257（`last_rx_ns/last_tx_ns/last_activity_ns` 位于快照内）。
- 触发/影响：合法 RTP/RTCP 在 deadline 前数毫秒到达但 lane 尚未到下一次 10ms 快照
  发布点时，session 读到的是旧 `last_activity_ns`，在 deadline 立即满足条件并
  `SWITCH_CAUSE_MEDIA_TIMEOUT` 挂机，尽管媒体流仍在继续；抖动/负载下即使没有丢包也会
  出现误挂机，且 ±10ms 精度断言与“最多 10ms 发布滞后”叠加不可同时满足。另外
  §5.1:222-223 文本同时写 `>=` 与“用 `>` 与 legacy check_timeout 对齐”，边界语义不一致。
- 修复建议：把 `last_activity_ns` 作为单独 `_Atomic uint64_t`（lane 每合法包
  `atomic_store_explicit(relaxed)`/release 更新，成本极低，不违反“不每包发布整份
  快照”），session 在 deadline 直接 acquire 读该原子值判定；或 deadline 检查发同步
  `stats_query`/`activity_query` 关键命令取 lane 当前值，并在判定中加保守的
  `snapshot_max_age` 裕量（需保证不会把超时延迟超过门禁）。统一 `>` 边界并与 legacy
  oracle 逐字节对齐，补“通话持续到 timeout 边界前 1–10ms 仍有合法包”的定向测试。

#### S4-05 — MEDIUM：关键命令环满/50ms ack 超时即一刀切 QUARANTINE+立即挂机，正常负载/瞬时拥塞即可触发错误挂机与 fd 泄漏级联

- 证据：v4 §6.6:380-385（关键环 64 槽，`tx_ctl/reset_activity` 也在关键环；环满立即返回
  `MEDIA_PLANE_BUSY`，同时称“绝不阻塞或丢失关键命令”语义矛盾）、§6.4:336-342（**任何**
  关键命令入队失败、session 等待 ack 超时 → 进入 `LANE_FAULT_QUARANTINED`、禁止
  close/free、fd 滞留、立即挂机）、§1.3:55（`control-timeout-ms` 默认 50ms，范围
  10..200）、§6.4:343-349（heartbeat fault 超时才 500ms）、§5.2:241（quarantine →
  hangup）。
- 触发/影响：50ms ack 超时远小于 500ms lane fault 判定；在 2000/5000 calls 高负载、
  多 leg 同 lane、OS 调度抖动或 flood 批处理（见 S4-08）下，lane 可能短暂 >50ms 才处理
  到下一条关键命令，session 立即把健康 lane 判为 quarantine 并挂机，同时把 fd/slot
  泄留置 quarantine registry；大量 rtcp `tx_ctl`/`reset_activity` 瞬时占满 64 槽关键环
  也会触发同一路径。结果可能是负载越高越多正常通话被误挂机、fd 无法回收，形成级联
  故障；与 tx_ctl 失败本应“丢弃/计数/最多降级”的语义不符。
- 修复建议：按命令类型区分失败策略：①`tx_ctl`/`reset_activity` 入队满或超时不 quarantine
  (tx_ctl 返回 BUSY/计数/可选降级，reset 可由 legacy/快照路径重试)；②`quiesce/remove`
  入队满应走有界重试/退避或专用协调通道，不立即挂机；③只有确认 lane 失联（heartbeat
  超过 `fault-timeout-ms` 未更新或 supervisor 显式 fault）才进入
  `LANE_FAULT_QUARANTINED`+立即安全挂机；单个 ack 超时但 heartbeat 仍新鲜时停留在
  `QUIESCING/WAIT_RECLAIM` 且**同样禁止** close/free，必要时 session 可先 hangup 但
  fd/slot 等 lane 回收，避免健康 lane 被误隔离。修正“关键环满返回 BUSY 但绝不丢失”
  的矛盾表述（改为“返回 BUSY，由调用方决定重试/降级，不静默丢弃且不阻塞 lane”），并
  增加高负载下 ack 延迟 20–100ms 的故障注入断言不误 quarantine/不误挂机。

#### S4-06 — MEDIUM：shutdown/drain 对 1024 legs/lane 逐 pair 发关键 quiesce 与 64 槽关键环冲突；被 quarantine 的 pair 在 lane 暂停后恢复时缺少 lane 侧自停检查

- 证据：v4 §6.4:350-353（`DRAINING` 禁止新 pair_add，通知所有活跃 pair quiesce，超时转
  quarantine，lane join 后释放 pool）、§1.3:48（`max-legs-per-lane` 最高 8192，默认
  1024）、§1.3:54/§6.6:380（关键环 64 槽，quiesce 占关键环）、§6.4:346-349（supervisor
  请求 lane drain/停止并 join；迟到 ack 只回收）。
- 触发/影响：一个 lane 最多 1024 legs=512 pairs；drain 如果由 supervisor 对每个活跃 pair
  入队 `pair_quiesce`，64 槽关键环必然溢出（且此时按 §6.4 入队失败还会触发 quarantine
  并发告警），无法保证“通知所有活跃 pair”；即使逐批 pace，期间 lane 仍在处理数据面，
  join 可能被拖长。另一方面，被标记 quarantine 的 pair 只在 session/supervisor 侧记录
  fault；如果 lane 曾短暂停滞（fault 判定）随后恢复运行，在 supervisor 的停止请求送达
  前（或该请求也因关键环满失败）它会继续对已挂机 pair 执行 recv/sendto 转发媒体。
- 修复建议：增加 lane 级一次性 `DRAIN_ALL/STOP` 路径（不占普通关键环配额或使用独立
  supervisor 控制位/原子状态），lane 在每个 poll 迭代检查全局/lane `_Atomic drain_state`
  与每个 leg 的持久 `QUARANTINE/FAULT` 标志，先停止对该 pair 的 RX/TX 与投票，再按
  快照/ack 逐批释放；drain completion 用 lane 本地计数+一个汇总 completion，避免逐 pair
  入队；quarantine 回收与 drain 共享该 lane 侧检查，确保恢复后的 lane 在完成任何
  recvmsg 前先看到 fault 标志；补 1024/8192 legs drain 与 lane 短暂停滞后恢复的故障
  注入测试。

#### S4-07 — HIGH：`lane join 后释放 pool` 与 `迟到 session handle 返回 LANE_STOPPED` 矛盾，存在 shutdown 后 handle 查表 UAF

- 证据：v4 §6.4:350-353（`... lane join 后释放 pool；迟到 session handle 返回
  LANE_STOPPED`）、§6.6:385/405（session 持有 `(lane,slot,generation)` handle 与
  private ownership 表，quarantine/session destroy 可延迟释放）、§6.1:299-304（B 可在
  A 消失后继续操作）。
- 触发/影响：session 若仍持有 `(lane_index, slot, generation)` 并在 lane pool 已释放后
  调用 API（挂机清理、迟到事件、cancel 的 completion 回调等），lane 表/pool 指针已
  失效，查表即 UAF；无法在 pool 已释放后“返回 LANE_STOPPED”。若为了返回该错误而保留
  lane 表，则“释放 pool”与生命周期边界未定义，谁在何时可安全回收 session 侧 handle
  也未写死。quarantine 路径同样可能持有 lane 引用跨越 drain。
- 修复建议：把 lane 元数据/句柄表与 lane 数据面 pool 分开：句柄表（或全局 lane
  registry）在 STOPPED 后保留为不可变/原子状态直到确认无 session 持有 handle，或每个
  session 对 lane 持有一个引用计数（获取时校验 RUNNING/DRAINING，STOPPED 后仅能读取
  状态并返回 `LANE_STOPPED`）；drain 先撤销/回收所有 session handle（quiesce/quarantine
  完成后广播/等待引用归零），再释放 pool（pool 与句柄表通过同一 refcount 保护）。私有
  头明确 handle 的 acquire/release API 与“最后一次引用归零后 free”的所有者；补
  “drain 期间/完成后 session 并发调用 get_stats/quiesce/destroy → 必须返回
  LANE_STOPPED 且 ASAN 无 UAF”测试。

#### S4-08 — MEDIUM：lane 每轮先处理“全部数据事件”再处理关键控制命令，per-fd 包上限未数值化，flood 下无法保证 50ms quiesce/心跳界

- 证据：v4 §6.5:364-368（⑤步顺序：②处理全部数据事件“含每 fd 包上限”→③才处理关键控制
  命令；④retire；⑤心跳）、§1.3:53-56（`max-events` 64..1024、`control-timeout-ms`
  50ms、`batch` 1..32）、§6.4:343-344（称“即使 flood 下每轮至多 max-events+控制命令
  保证心跳”）、§6.6:380-385（关键环处理）。
- 触发/影响：`max-events=1024`、每 fd 若按 Linux burst/recvmmsg 或 level-triggered
  kqueue 读取最多 batch/上限包，一轮可能处理 1024 fd × 32 包 ≈ 3.3 万包后再看关键命令；
  在 500kpps/多 lane 或单线程慢机下处理时间可超 50ms，导致 quiesce ack 延迟→按 S4-05
  触发 quarantine/挂机，同时 heartbeat `heartbeat_epoch` 更新被拖慢→supervisor 可能误判
  lane fault（500ms）。反过来若为了心跳频繁退出批次又会牺牲吞吐；当前没有数值化的
  每轮包/字节预算与控制命令检查点。
- 修复建议：写死每轮工作预算（例如每 fd 每轮最多 `batch` 包且总包数/总 syscall 有上限，
  或每处理 K 个 fd/每 N 包检查一次关键命令/mailbox 与 heartbeat epoch，优先于继续
  recv）；控制命令/心跳检查点至少每 ≤5ms 计时的等效包预算执行一次（不依赖 wall clock
  可在每 fd 边界检查 mailbox 非空快速原子标志）；保证 quiesce 在当前包完成后即停，
  剩余 ready 事件留到下一轮或丢弃；补 flood（>1M pps 注入持久可读 socket）下
  quiesce ack 延迟 ≤ control-timeout、heartbeat 间隔 ≤ heartbeat-ms 的实测门禁。

#### S4-09 — LOW：FAST_RELAY session API 白名单仍是类目级/“等”表述，未形成符号级可执行清单

- 证据：v4 §6.6:407-415（允许项为“channel/session 控制/signal/messages/... 等”，禁止
  项结尾“等”；“API 清单与负向测试加入阶段 1 门禁”）、§6.6:404-406（ownership 表只
  承诺落在私有头）。
- 触发/影响：`switch_rtp_ready`、`switch_rtp_get_stats`、`switch_rtp_ping`、
  `switch_rtp_set_local_address`、`switch_rtp_udptl_mode`、`switch_rtp_set_flag`/
  `clear_flag`、`switch_rtp_write_rtcp` 等具体符号是允许读快照、改道 coordinator 还是
  直接拒绝未逐一冻结；实现时若遗漏某个入口，session 线程可能直写 lane-owned 字段/
  socket 破坏单写者，或不返回预期错误，负向测试也无从枚举。
- 修复建议：在阶段 1 前于私有头/设计附录列出 `switch_rtp_*`/core-media 相关
  FAST_RELAY 期间符号级三列表（allowed-snapshot / route-to-coordinator / reject），
  标明各自错误码/是否触发降级；为每项加至少一个并发负向测试（FAST_RELAY 下调用不
  改动 lane-owned 字段、不 close fd）。

#### S4-10 — LOW：tx_ctl/数据报校验细节、等待协议边界、测试门禁与文档引用收尾

- 证据：v4 §4.1:188-189（tx_ctl “校验包长/RTCP header/type/generation/目标 fd”未给上界与
  length 字段规则）、§3:123-126、148-152（`MSG_TRUNC` 未区分 recv 入参 flag 与
  `msg_flags`；未写 `recvmmsg` 部分批出错继续/终止与槽位回收）、§6.6:392-397（eventfd
  计数排空顺序、condvar 是否需互斥锁/超时与 pending 重新检查次序可更明确）、§4.2:200
  （“与丢失唤醒协议见 §8”实际在 §6.6）、§4.1:187（ownership 表写“§8 ownership 表”
  但实际在 §6.6/私有头）、§8.4:555-556（声称 v2 I/O 条款“显式列在本文件 §6.1/§8 与
  §1.3”，正文未见 macOS level-triggered 单包读取/不每包 EAGAIN/不跨 fd 合并/热路径零锁
  等条文）、§8.3:540-546（测试矩阵未显式列出 shutdown/部分初始化回滚/drain 幂等/迟到
  handle/重复 fd/非 UDP/族不匹配 pair_add 拒绝/API 白名单负向；soak 仅写“长”未给时长与
  fd/RSS 阈值）、§5.3:246-257 快照 schema 未列 `DOWNGRADE_REQUIRED`/reliable fault bit/
  per-leg fallback reason。
- 修复建议：①tx_ctl 明确 `len <= 2048`（或 slot cap/MTU 上限）、RTCP version/PT 白名单、
  length 字段与字节长度严格一致、compound 包边界解析、只能目标准备好的 RTCP 输出 fd
  （拒绝 RTP fd）并校验 generation/leg 归属，畸形即返回错误+计数；②`MSG_TRUNC` 明确为 recvmsg 的 `msg_flags & MSG_TRUNC`（Linux 可传入 `MSG_TRUNC` 取真实
  长度，macOS 验证截断/长度行为）并在短于 family 长度或 `msg_namelen` 异常时丢弃；
  `recvmmsg` 部分批中单条 error/截断的继续/终止策略与未消费槽位回收写死；③eventfd
  排空/condvar 互斥与 spurious wake 处理写成伪码；④修正上述章节引用；⑤§8.3 增补
  shutdown/rollback/drain/迟到 handle/重复 fd/API 白名单负向门禁用例，明确 soak 时长
  （如 ≥10 分钟或 ≥1e6 pair churn）与 fd/RSS/malloc 泄漏阈值；⑥§5.3 schema 补齐
  `DOWNGRADE_REQUIRED`、可靠 fault bit、per-leg fallback 原因与 drop 计数。

### 第四轮结论与阶段 1 前置项

**Verdict: ACCEPT WITH CHANGES**。v4 对第三轮 R3-01..R3-06 的主体契约（token+generation
与复用顺序、quarantine/延迟回收/无 lane 依赖挂机、C11 原子与私有头 ownership、RTCP
有界队列+持久必达降级、MSG_TRUNC/短包/零长/tx_ctl 校验、最终 eligibility 冻结+shutdown
状态机+测试矩阵）已实质收敛，方向与首期范围保持可接受；**无遗留 BLOCKER**，但存在
4 项 HIGH 新缺口与若干 MEDIUM/LOW。阶段 1 编码开始前必须完成：

1. **S4-01（HIGH）**：token 增加 fd 角色/独立 fd token，使 epoll/kqueue 都能把事件
   精确绑定到 RTP 或 RTCP fd；明写 generation 每次分配递增与定向测试。
2. **S4-02（HIGH）**：修正 seqlock 非原子字段的 C11 data race/UB（`_Atomic` 字段或
   无竞争双/三缓冲发布），定义重试兜底，TSAN 必过。
3. **S4-03（HIGH）**：定义 lane 安全写入/唤醒 per-session 可靠 fault bit 的 refcounted
   wake 对象与生命周期（禁止裸 session 指针/stale eventfd），明确通知对象与观察路径。
4. **S4-07（HIGH）**：分离/引用计数保护 lane 句柄表与 pool，保证 `LANE_STOPPED` 可在
   pool 释放后安全返回，杜绝 shutdown 后 UAF。
5. **S4-04 ~ S4-06、S4-08（MEDIUM）**：修 media_timeout 快照滞后误挂机；区分关键命令
   失败策略避免 50ms ack 超时/环满误 quarantine 挂机；补 lane 级 DRAIN_ALL/lane 自停
   检查与 drain 容量；给 lane 每轮/每 fd 包预算并保证控制命令/心跳检查点，flood 下
   quiesce/心跳界可测。
6. **S4-09/S4-10（LOW）**：落符号级 API 白名单、tx_ctl/MSG_TRUNC/recvmmsg 细节、章节
   引用修正、shutdown/rollback/drain/负向测试与 soak/泄漏阈值补齐。


---

## 第四轮复核（v4.1）

复核对象：`docs/review/media-dataplane/redesign-v4.1.md`（338 行，2026-12-15；优先级
v4.1 > v4 > v3 > v2；补丁只收敛第四轮 HIGH/MEDIUM 残余，未实现核心代码）。只读复核，
未修改设计或源码。下列 `§/行号` 指 v4.1 文档行号；未在 v4.1 重述的 v4 条款在无冲突时
继承。

### 更新 Verdict

**ACCEPT WITH CHANGES** —— v4.1 已实质关闭 S4-01/02/03/04/05/06/08：
token 改为 `slot:16 | role:3 | generation:45` 且每个 polled fd 占独立 slot（含 kqueue
`ident` 校验）、统计快照全 `_Atomic`+seqlock 且不再 4 次返回半更新副本、唯一
eventfd/pipe 唤醒协议与 refcounted `media_plane_wake_t`（wake_fd 仅最后引用关闭）、
每 leg `_Atomic last_activity_ns`+`>` 判定、关键命令分级不误 quarantine、lane 级
`lane_control_flags`+切片轮询预算+RTCP 嵌入式 ring 所有权与 lane 侧 quarantine 自停。
S4-07 部分关闭；S4-09/10 仍为 LOW 残余。但 v4.1 新引入/暴露 **3 项 HIGH 与 1 项
MEDIUM**：MPSC 邮箱伪码的 head 回归/满判定竞态、`media_plane_state` 与
`switch_rtp_break`/legacy 操作的切换竞态（stale fd/双写）、handle/registry 引用生命周期
与 STOPPED 查找矛盾（drain 死锁或 UAF）、coordinator lease 分裂脑与 TTL/tick 配置失配。
其中 S4.1-01/02/03 必须在阶段 1 编码前关闭。

### S4-01..S4-10 逐项状态

| 项 | 状态 | 核对结论与残余 |
|---|---|---|
| S4-01 | **已关闭** | v4.1 §4:140-158：token 64-bit `slot:16\|role:3\|generation:45`；每 polled fd 独立 slot（leg_slot/fd_kind/fd/generation/state）；事件校验 slot/state/role/generation 且 kqueue `ident==entry.fd`；CONTROL_FD 固定 role slot；RTCP output 非 poll 只入 ownership/budget；每次分配递增 generation；45-bit wrap→DRAINING；补 role mismatch/RTP+RTCP 同批/kqueue 测试。残余仅配置预算边界（S4.1-05）。 |
| S4-02 | **已关闭** | v4.1 §4:98-106：跨线程字段/快照字段/slot/seq/gen/refcount 全 `_Atomic`；seqlock 奇偶 version + 字段 relaxed store + release 偶数；读者 acquire ver→relaxed 字段→acquire fence/再读 ver，不一致重试直到稳定，明确不返回半更新副本；数组逐项 `_Atomic`；TSAN 无报告。残余仅建议把第二次 ver 读的 C11 原子形式写成明确 acquire load/fence 伪码（S4.1-06 LOW）。 |
| S4-03 | **已关闭** | v4.1 §4:107-117、§5:233-245：唯一 eventfd/pipe 唤醒，`media_plane_wake_t` 含 pending_bits/fault_bits/refcount/wake_fd；session 持一引用，lane 注册持不透明 handle 引用、不存 session 指针；session destroy 只 release 自己，lane 在 remove ack/quarantine 回收后 release，最后引用者关闭 wake_fd；负向测试覆盖 session 先毁+迟到溢出/迟到 ack+fd 复用。唤醒循环 read→exchange→drain→重读 pending→阻塞 read 无丢失唤醒。残余仅 pair_add 失败/取消路径的 lane 引用归还与注册撤销需明写（S4.1-06 LOW）。 |
| S4-04 | **已关闭** | v4.1 §3:56-72：每 leg 独立 `_Atomic uint64_t last_activity_ns`，合法 RTP/RTCP 到达 relaxed store；初始从 legacy `last_media` 换算基线；deadline 时 session acquire 读（或 activity_query）按毫秒 floor、`elapsed_ms > media_timeout`（不使用 `>=`），未超时按最新值重排；补边界前 1–10ms 合法包/仅 RTCP 用例。 |
| S4-05 | **已关闭** | v4.1 §4:178-186：按命令类型分级——`pair_add` 失败/超时且心跳新鲜→回滚 legacy 不 quarantine；`quiesce/remove` 满→保留槽/1..10ms 退避重试，仍失败但心跳新鲜→`QUIESCING/WAIT_RECLAIM` 禁 close/free、可先 hangup 等 lane 回收；`tx_ctl/reset_activity` BUSY/超时→返回 BUSY/计数/降级，绝不 quarantine；仅 heartbeat 超 `fault-timeout-ms` 或 supervisor 确认 lane fault→quarantine+安全挂机。残余仅 key-ring 分区容量与配置范围不一致（S4.1-05）。 |
| S4-06 | **已关闭** | v4.1 §4:187-191：lane 级 `_Atomic lane_control_flags(DRAIN_ALL/STOP)`，supervisor 置位+wake control fd；lane 每 poll/切片检查，停止新 RX/TX，检查每 leg `QUARANTINE/FAULT` 持久标志，停顿恢复后 recv 前先停 quarantined pair；分批快照+一个汇总 completion 不占逐 pair 关键环；补 1024/8192 legs drain 与恢复自停测试。pool 释放与 handle ref 的衔接归 S4.1-03。 |
| S4-07 | **部分关闭** | v4.1 §4:192-198：全局 `media_plane_registry_t` refcount 包含 lane 元数据/slot 表，data pool 受 registry ref 保护；handle_acquire/release；API 校验 RUNNING/DRAINING/STOPPED，STOPPED 返回 `LANE_STOPPED`；drain 置 STOPPED 等 handle ref 归零后释放 pool；补并行 API ASAN 测试。残余：handle ref 只在 `session destroy` 释放与 drain 等待全部 ref 归零冲突（活跃会话 quiesce 回 legacy 后仍持 ref → drain 无法在会话存活时完成），且“STOPPED 不查已释放表”要求 metadata 在 handle ref 归零后仍可安全访问；见 S4.1-03。 |
| S4-08 | **已关闭** | v4.1 §4:166-177：poll_wait 超时取 min(next heartbeat, snapshot, deadline, control_tick)；每 ≤64 包或 `max-fd-packets=batch`（默认1，burst≤32）检查关键邮箱非空原子标志与 heartbeat；单轮总包 ≤ `maxevents*batch`（默认 256）；关键命令在当前单包完成后、下一包前处理，剩余 ready 事件留待下一轮或按 quiesce 丢弃；heartbeat ≤10ms/切片；补 flood quiesce ack/heartbeat 门禁。残余仅切片内“或”语义与极值预算建议在实现契约再精确（S4.1-06 LOW）。 |
| S4-09 | **部分关闭（LOW）** | v4.1 补了 `switch_rtp_break/switch_core_media_break` 的 FAST 无 socket 副作用路径与统一 wake_waiters，但未给符号级完整 API 允许/改道/拒绝表及逐符号负向测试（v4 §6.6 仍为类目+“等”）；见 S4.1-07。 |
| S4-10 | **部分关闭（LOW）** | v4.1 §4:199-210 改为 session 只发 `rtcp_generate_tx`、lane 自建 SR/RR，客观上消除了 session 传入畸形 RTCP 字节的大部分 tx_ctl 攻击面；但 v4 的 `MSG_TRUNC`/短包/零长/recvmmsg 部分批错误细节未在 v4.1 重申或钉死，文档旧引用/测试项收尾仍缺；见 S4.1-07。 |

### 第四轮 v4.1 残余阻断项（S4.1）

#### S4.1-01 — HIGH：MPSC 控制邮箱伪码的 `head.store(ticket+1)` 会在多生产者下回退 head，且 head/tail 差满判定与 Vyukov 槽 seq 协议不自洽

- 证据：v4.1 §4:118-126（生产者用 `head` ticket/CAS 非阻塞占槽 → store payload →
  `seq.store(ticket+1, release)` → `head.store(ticket+1, relaxed)`；消费者
  `seq.load(acquire)==tail+1` 取 payload 后 `seq.store(tail+capacity, release)`；满判定
  用 head/tail 差）。
- 触发/影响：多生产者场景下，若 `head` 已在占槽时 CAS 推进到 ticket+1，两个生产者
  乱序完成发布时，先占低 ticket 的生产者稍后执行的
  `head.store(ticket+1, relaxed)` 会把已推进到 ticket+2 的 `head` **写回较小值**，
  后续 CAS 可能重复发出相同 ticket 并覆盖同一槽；若 `head` 不在占槽时推进，则无法
  分配唯一 ticket，且“满判定用 head/tail 差”在已占槽未发布期间会误判满/空或允许
  覆盖未消费槽。payload 用 plain/relaxed 写、槽释放/复用仅靠 seq release、但生产者
  占槽前未要求 acquire 读槽 `seq`（需与消费者 `seq.store(tail+capacity, release)`
  配对），槽可能被消费者仍在拷贝时覆写（data race/命令损坏）。关键命令环承担
  pair_add/quiesce/remove 等生命线命令，损坏会造成丢命令/误 quarantine/挂机。
- 修复建议：改用标准 Vyukov MPSC 算法并贴伪码：producer `pos=head.load(relaxed)`，
  循环读 `seq=cell[pos%cap].load(acquire)`，`diff=seq-pos`：`<0` 返回 BUSY，`==0`
  时 `CAS(head,pos,pos+1,acq_rel)` 成功才写 payload，`seq.store(pos+1, release)`；
  **发布后不再 store head**。consumer 单线程 `tail` 本地推进，`seq.load(acquire)
  ==tail+1` 后读 payload，`seq.store(tail+cap, release)` 归还。满/空一律由
  `seq - pos` 判定，不用 head/tail 差；若保留按类型保留区，可为每类型独立 Vyukov 环
  而非在单环内切分。补多生产者并发入队/乱序发布/槽回绕/消费者慢拷贝 TSAN 压测。

#### S4.1-02 — HIGH：`media_plane_state` 原子读与 handoff 状态切换缺少线性化屏障，`switch_rtp_break`/legacy setter 可能穿透到 LANE_OWNED socket

- 证据：v4.1 §1:9-15（`media_plane_state` 为原子态；`switch_rtp_break()`/
  `switch_core_media_break()` 在 `!= SESSION_OWNED` 时不取 `flag_mutex`/不写 socket，
  否则“legacy 路径原样”，即取 `flag_mutex` 后可能 `ping_socket()`/`sendto`）、
  v4 §6.1:277-296（A/B 停止 read/write 后 lane pair_add 取得 LANE_OWNED）、§6.6:407-415
  （其它 setter/故障 API 改道 coordinator）。
- 触发/影响：`break` 或其它旁路线程（信令/事件线程）若在 handoff 切换前读取到
  `SESSION_OWNED`，随后 handoff 将状态改为 `WAIT_CONTROL/LANE_OWNED` 并由 lane 接管
  并可能替换/关闭 socket，该线程进入 legacy 分支获取 `flag_mutex` 后仍执行
  `ping_socket/sendto`，与 lane 并发写同一 socket/在 fd 已切换后写该 fd（stale fd/
  双写者，CWE-672 类）。原子 state 读取本身不等待已在途的 legacy socket 操作，切换方
  也未等待“所有观察到旧 state 的操作退出”就启动 lane。同理新 `wake_waiters` 与旧
  cond 混合路径需保证不绕过该屏障。
- 修复建议：为每个 `switch_rtp_t` 的 legacy→lane 切换建立线性化协议：handoff 方在
  `flag_mutex`（或独立 per-rtp `owner_rwlock`）下把 state 置为 `WAIT_CONTROL` 并等待
  在途 legacy 操作 epoch/引用归零，之后才能发 pair_add/让 lane 接管；`break`/setter
  legacy 分支必须在持相应锁后**二次检查** state，且仅在仍 `SESSION_OWNED` 时才写
  socket/flag；lane 接管后所有旧 state 观察者要么看到新 state 走唤醒，要么完成退出。
  `switch_core_media_break` 等所有可能写 socket/flag 的入口统一走该 gate（对照符号级
  白名单逐项验证）。补 break/setter 与 handoff/pair_add 并发故障注入（TSAN+
  ASAN，检查无 socket 写入 lane-owned fd）。

#### S4.1-03 — HIGH：handle/registry 引用生命周期与 STOPPED 查找仍矛盾（drain 在活跃会话下无法完成，或释放 pool 后迟到 handle 查表 UAF）

- 证据：v4.1 §4:192-198（session 对 lane 持 handle ref，每次 API 先 ref 校验 state，
  STOPPED 返回 `LANE_STOPPED`“不查已释放表”；drain 先置 STOPPED 并等待**所有 handle
  ref 归零**再释放 pool；session destroy release handle ref）、§4:187-191（DRAINING
  通知活跃 pair quiesce；quiesce 后会话回 legacy 但 session 仍存活）、§1 与 §6 的
  coordinator/hangup 流程。
- 触发/影响：①若 handle ref 由 session 创建持有、仅 session destroy 释放，则 DRAINING
  把活跃 pair quiesce 回 legacy 后，会话仍存活并继续持有 handle ref，drain 永远等不到
  归零 → 只能超时 quarantine/等进程退出，无法“graceful drain 后释放 pool”；②若为了
  让 drain 完成而在 pair remove 时释放 handle ref，则 session 之后调用
  get_stats/quiesce/destroy 时如何安全 `handle_acquire`？原 handle 指向的
  registry/lane metadata 若随 pool 释放，`STOPPED 不查已释放表`无法成立——查 state
  本身就需访问 live registry，构成 UAF；③`handle_acquire` 与 drain 释放 pool 之间若无
  全局 registry 生命周期保证（session/global 持 registry ref），存在 acquire 后查
  已释放表的竞态。
- 修复建议：把 registry/lane metadata 与 data pool 生命周期解耦并写死引用点：
  registry 本身由全局/每 session 持有的强引用保证至少活到所有 session 销毁（或提供
  永不释放的 global handle table 查 STOPPED 状态），data pool 单独在最后一 pair 移除/
  handle 失效后释放；明确 handle ref 的获取/释放点（建议每个 FAST pair 一份 handle
  ref，pair remove ack/quarantine 回收完成即由 session 释放；单次 API 调用再用
  registry 内 short-lived ref 校验），DRAINING 通过 quiesce 生成 stop 事件让所有活跃
  会话释放 pair handle ref，从而 ref 归零可完成且不依赖 session destroy；STOPPED 查找
  只访问仍存活的 registry 状态表，不跟已释放 pool/slot 指针。补“活跃 legacy session
  存在时 drain 完成”“drain 释放 pool 后 session 并发 API 返回 LANE_STOPPED” ASAN/TSAN
  测试。

#### S4.1-04 — MEDIUM：coordinator lease 缺少 fencing，TTL 与 tick 配置范围失配可误接管健康 A（双 coordinator/race）

- 证据：v4.1 §1:25-33（A 在 control wake 与 `rtp-dataplane-coordinator-tick-ms=100`
  默认、范围 10..1000 刷新 `_Atomic coordinator_epoch`；lease TTL =
  `3*control-timeout-ms`（≥150ms）；B 只读检查，lease 过期后成为 acting coordinator；
  B 的 coord_request 超时在 lease 未过期时转 quarantine/hangup；双挂机/同时 request
  用 pair token 幂等）、v4 §1.3:55（`control-timeout-ms` 范围 10..200，默认 50）。
- 触发/影响：①配置 `control-timeout-ms=10` 时 TTL=30ms，而 tick 最小可为 10ms、
  默认 100ms；A 按默认 100ms 刷新一次时 lease 早已过期，B 会反复误判健康 A 失效并
  接管；即使默认值 TTL 150ms 也仅比 tick 100ms 多 50ms，高负载/调度抖动下 A 一次
  刷新延迟 >50ms 即被接管。②B 成为 acting coordinator 后，A 线程若只是慢而非死亡，
  恢复后仍以为自己是 coordinator，可能继续发 RESUME_LEGACY/quiesce/remove；lane 目前
  没有按 coordinator_epoch/fencing token 拒绝旧 A 的命令，pair token 幂等只覆盖第二
  次 quiesce/remove，不阻止 A 的恢复/进入命令与 B 的操作交错（双 coordinator 竞态，
  可能导致 B 已挂机而 A 恢复 legacy 或状态机错乱）。③B 在 lease 未过期且 coord_request
  超时即 quarantine/hangup，若 A 只是短暂忙仍可能误挂机。
- 修复建议：①强制配置约束 `lease_TTL >= max(3*control_timeout, 4*coordinator_tick)`
  并在 §1.3 校验/回滚非法组合，默认保证 ≥3 个 tick 丢失容忍；②引入 coordinator fencing：
  B 接管先 CAS/fetch_add 递增全局/pair `coordinator_epoch` 并带 epoch 写入 lane 控制
  命令，lane/pair 只接受 epoch ≥ 当前记录的 coordinator 命令，旧 epoch 的 A 命令返回
  `STALE_COORDINATOR` 并让 A 自查 lease/epoch 自动降级；A 每次发命令/恢复前必须确认
  仍持有最新 epoch；③coord_request 超时且 lease 未过期建议重试/退避而非直接
  quarantine/hangup；补配置边界（timeout=10/tick=1000）与 A 短暂停滞 150–500ms 后
  恢复的故障注入，断言无双执行/无错误接管。

#### S4.1-05 — LOW/MEDIUM：key-ring 保留区固定 64 与配置范围 16..256 不一致；默认 fd 预算 2048 与每腿最多 3 fd 名义不一致

- 证据：v4.1 §4:124-126（`rtp-dataplane-key-ring=64`，范围 16..256；quiesce/remove
  16 + pair_add 16 + tx_ctl/reset_activity 32 = 固定 64 槽）、§4:141-146（
  `max-fds-per-lane` 默认 2048“=1024 legs RTP+RTCP”，每腿 polled/非 poll 最多 3 fd）。
- 触发/影响：若配置 key-ring=16/32，而保留区写死总和 64，会产生越界分配或实际容量与
  配置不符（配置校验/内存安全风险）；若 >64，多出的槽归属未定义。`max-legs=1024` 与
  `max-fds=2048` 在存在独立 RTCP output（每腿 3 fd）时最多接纳约 682 腿就拒绝，
  虽安全拒绝但配置语义与默认值不一致，易造成验收容量误判。
- 修复建议：保留区容量按配置比例或固定下限校验（要求 key-ring ≥64 或在文档定义
  各分区由独立配置项给出且总和=key-ring）；`max-fds-per-lane` 默认值/文档按最坏
  3 fd/leg 复核（或明确 RTP 1+RTCP input 1 默认 2048 且独立 output 额外计费导致容量
  下降并纳入容量测试）。

#### S4.1-06 — LOW：RTCP ring 双向 acquire 顺序、嵌入式 ring 内存规模、pair_add 失败 wake 引用归还与 seqlock 精确原子形式需收尾

- 证据：v4.1 §4:133-139（lane 单写 `head` release，session 拷贝后 `tail.store(release)`
  归还；未显式写 session 读前 `head.load(acquire)`、lane 覆写前 `tail.load(acquire)`；
  每腿嵌入式 `rtcp_ring[4]`×2048B≈8KB；容量 1..8“计入 lane 内存/fd 预算”但无总上限）、
  §5:235-239（pair_add 注册 wake_t 持 ref；未写 pair_add 入队失败/取消/回滚时 lane
  侧引用如何撤销与释放）、§4:100-106（seqlock 读者“acquire fence/读 ver”未写成明确
  两次 acquire load + fence 伪码）。
- 触发/影响：RTCP ring 若未双向 acquire 同步，lane 覆写已归还槽与 session 拷贝存在
  release/acquire 缺失风险（TSAN 可检出）；默认 1024 腿/lane 嵌入式 ring 约 8MB，
  8192 腿上限于 64MB/lane，64 lane 可达 GB 级，需内存预算上限防配置放大；pair_add
  失败/取消若 lane ref 未归还导致 wake_t/wake_fd 泄漏（fd 耗尽）；seqlock 精确
  acquire fence 语义写死可避免实现者漏屏障。
- 修复建议：RTCP ring 明确 session：`tail` 本地、`head.load(acquire)`→拷贝→
  `tail.store(release)`；lane：`tail.load(acquire)` 判满→写项→`head.store(release)`；
  pair quiesce/释放时断言 tail==head 或计入 drop；增加 lane 总内存预算校验/ring 容量
  按内存预算自动降级；明写 pair_add 失败/取消的 lane wake 注册撤销与 ref release
  （producer 持 ref 直到确认未注册/注册失败返回）；seqlock 读者伪码明确
  `v1=load(acquire); fields relaxed; atomic_thread_fence(acquire); v2=load(relaxed)`
  或两次 acquire load 并以 TSAN/模型测试验证。

#### S4.1-07 — LOW：S4-09/S4-10 残留收尾（符号级 API 白名单、MSG_TRUNC/recvmmsg 细节、文档引用与门禁）

- 证据：v4.1 §1:9-21 只明确 `switch_rtp_break/switch_core_media_break` 与
  `wake_waiters`；未附 `switch_rtp_*` 符号级 allowed/route/reject 三列表与逐符号
  负向测试；v4.1 §4:199-210 改为 lane 生成 RTCP 后，旧 tx_ctl 入参校验风险下降但
  `rtcp_generate_tx` 的 deadline_epoch/generation/leg 校验与失败错误码应冻结；v4 的
  `MSG_TRUNC`（入参 flag vs `msg_flags`、macOS 语义）、短包/零长、sockaddr
  `msg_namelen` 校验及 `recvmmsg` 部分批单条 error/截断/槽位回收语义未在 v4.1 重申；
  v4.1 未补 shutdown/部分初始化回滚/drain 幂等/迟到 handle 之外的重复 fd/非 UDP/
  族不匹配/API 白名单负向门禁与 soak 时长/fd-RSS 阈值；v4.1 §4:133-139 等跨文档引用
 仍沿用 v4 编号（如 §8 ownership 表/§8 唤醒协议）。
- 修复建议：阶段 1 前在私有头/设计附录落符号级 API 表并逐项加并发负向测试；钉死
  `MSG_TRUNC`/msg_namelen/零长/短包/recvmmsg 部分批错误语义与 `rtcp_generate_tx`
  校验；补齐 §7/§8 门禁中 shutdown/rollback/drain/重复 fd/API 白名单/soak 指标与
  章节引用修正。

### 结论

**Verdict: ACCEPT WITH CHANGES**。v4.1 对第四轮 S4 的令牌/原子/seqlock/唤醒/fault 分级/
last_activity/drain/切片轮询/RTCP ring 各项收敛有效，S4-01..06、S4-08 已关闭，S4-07
部分关闭；但新暴露的 **S4.1-01（MPSC 邮箱竞态）、S4.1-02（break/setter 与 handoff
状态竞态）、S4.1-03（handle/registry 生命周期与 STOPPED 查找矛盾）为 HIGH，必须在
阶段 1 编码前修复**；S4.1-04（lease 分裂脑/TTL-tick 失配）为 MEDIUM，S4.1-05..07 为
LOW 收尾项。关闭这些残余后即可进入阶段 1 实现。

---

## 第四轮复核（v4.2）

复核对象：`docs/review/media-dataplane/redesign-v4.2.md`（264 行，2026-12-15；优先级
v4.2 > v4.1 > v4 > v3 > v2）。只读复核，未修改设计或源码。下列 `§/行号` 指 v4.2 文档行号。

### 更新 Verdict

**ACCEPT WITH CHANGES** —— v4.1 的 HIGH/MEDIUM 阻断项已基本关闭：标准 Vyukov MPSC
（S4.1-01）、`flag_mutex`+state 线性化的 legacy 入口（S4.1-02）、registry/pool 分离且
drain 不等 session handle 归零（S4.1-03）、seqlock/wake 精确序与 completion 状态机、
RTCP ring 动态容量与预分配回收（S4.1-06）、API 白名单补充（S4.1-07）均落地；无新增
HIGH。但仍有 **2 项 MEDIUM 残留**（coordinator fencing token 可被旧 A 刷新超越；RTCP
ring/leg 延迟释放在 drain 释放 data pool 时缺少所有权闭环，存在 UAF 路径）与若干 LOW
配置/时序收尾项；关闭 S4.2-01/02 前不建议开始阶段 1 编码。

### S4.1-01..07 / v4.1 复核项状态

| 项 | 状态 | 核对结论 |
|---|---|---|
| S4.1-01 | **已关闭** | §4:118-145：改为标准 Vyukov MPSC：`enqueue_pos/dequeue_pos` + 每槽 `seq` 初始 i；producer CAS `enqueue_pos pos→pos+1` 成功才写 payload、`seq.store(pos+1, release)`，不再发布后 `head.store`；consumer `seq acquire==pos+1` 取 payload 后 `seq.store(pos+cap, release)` + `dequeue_pos` release；满/空用 seq/pos 差与 cap 差，uint32 wrap 差值语义测试。关联 LOW：关键环范围 64..256 仍小于保留区合计 96（S4.2-03）。 |
| S4.1-02 | **已关闭** | §1:9-27：所有 legacy 入口（break/kill_socket/core_media_kill_socket/destroy/ping_socket 调用点）统一先取 `flag_mutex` 再校验 `media_plane_state/generation`；非 `SESSION_OWNED` 不 ping/不 shutdown/close/不写 socket/不置 flag，仅置 wake bit；handoff 在暂停并持锁下 SESSION_OWNED→WAIT_CONTROL→(lane ack)LANE_OWNED，quiesce ack 后持锁回 SESSION_OWNED；bridge 每 read/write 前校验 state/token；迟到控制消息按 token+generation+phase 丢弃。关联 LOW：`switch_core_media_kill_socket`/`switch_rtp_destroy` 与 `switch_rtp_kill_socket` 存在嵌套调用，实现需用 `_locked` 内部 helper，避免重复加同一 `flag_mutex` 死锁（S4.2-04）。 |
| S4.1-03 | **已关闭** | §4:180-190：registry（lane 元数据/slot 表）与 data pool 分离；registry 全局 refcounted 不随 drain 释放；session 持 handle ref 至显式 release；drain 置 STOPPED、停/join lane、等 completion 结算后释放 data pool，**不等待 session handle 归零**；之后 handle API 仅读 registry state 返回 `LANE_STOPPED`，不触碰已释放 pool；session destroy/leg 完全移除 release；并发 API ASAN/UAF 测试。残余在 RTCP ring 延迟释放与 pool 释放的衔接（S4.2-01）。 |
| S4.1-04 | **部分关闭** | §4:197-203：TTL 公式改为 `max(3*timeout, 2*tick+timeout)`（默认 150ms，修复 tick/TTL 失配）；B CAS 递增 epoch 获 fencing token，lane 校验 epoch 单调拒绝旧命令；lease 未过期先 WAIT_RECLAIM，过期才 CAS 接管；慢时钟/抢占/双挂机/旧 epoch 测试。残余：A 刷新仍描述为“`coordinator_epoch` 值+1 或时间戳+seq”，未区分 lease 心跳与独占 fencing token，旧 A 恢复后可能产生高于 B 的 epoch（S4.2-02）。 |
| S4.1-05 | **已关闭（残余 LOW）** | 关键环默认/范围 64..256、保留区合计 96 + spare 32 修正了默认矛盾，但范围下限 64 < 96、`max-fds=2048` 与每腿最多 3 fd 的配置语义仍待校验（S4.2-03 LOW）。 |
| S4.1-06 | **部分关闭** | §3:148-160、§4:169-179、§4:226-230：RTCP ring 改为每腿动态 `cap[1..8]` 嵌入式分配、`cap*sizeof(rtcp_event_t)` 计入 lane 预算、pair_add 预留/失败立即 release ring+wake ref、remove/排空后释放、quiesce 非阻塞 ack、remove 后session 仍可读 pending 事件（延迟释放/销毁丢弃计数）；seqlock 两次 ver 读+fence 伪码；wake pipe 精确序。残余：ring/leg 延迟释放与 drain 释放 data pool 的所有权冲突（S4.2-01）；双向 acquire load 与完成孤儿回收归属仍建议明写（S4.2-04 LOW）。 |
| S4.1-07 | **部分关闭（残余 LOW）** | §4:243-252 新增 FAST_RELAY allowed/prohibited 列表（含 break/kill_socket/destroy/remote_addr/flags/te/cng 等）并要求私有头完整符号表+grep/静态检查+TSAN 负向用例；但仍是枚举+“等”，未声明默认拒绝（default-deny），`switch_rtp_set_local_address`/`udptl_mode`/`enable_remote_rtcp_socket`/`reset_media_timer` 等本轮未点名，需由私有头静态门禁兜底（S4.2-03 LOW）。 |
| completion | **已关闭（残余 LOW）** | §4:146-155：INIT→ENQUEUED→RUNNING→DONE/FAILED，cancel 仅 ENQUEUED→CANCELLED CAS，lane 副作用前 CAS RUNNING，RUNNING 后 timeout 转 WAIT_RECLAIM 禁 close/free/复用，完成 store result release+wake+release ref，refcount 0 free，迟到 ack 按 generation/seq 丢弃；孤儿回收/WAIT_RECLAIM 期间 session 销毁时 completion 的回收者未指明（S4.2-04 LOW）。 |
| 控制线性化/API | **已关闭（残余 LOW）** | §1 与 §4:243-252 覆盖；`activity_query` 替代直接解引用（§4:168-169）避免 slot 复用 ABA/UAF，但仅保留 8 槽，512 腿同时 timeout 时需明确批量/退避延迟界（S4.2-04 LOW）。 |

### 第四轮 v4.2 残余项（S4.2）

#### S4.2-01 — MEDIUM：RTCP ring/leg 延迟释放与 drain 释放 data pool 的所有权冲突（潜在 UAF/泄漏）

- 证据：v4.2 §3:148-153（每 leg ring 在 lane 分配时定长分配；remove 完成后 session
  仍可读取 ring 中待处理事件，**leg 内存延迟释放到 session drain/remove ack 或
  quarantine 回收**）、§4:180-190（drain 置 STOPPED、停止/join lane、等待命令
  completion 结算后**释放 data pool**，不等 session handle 归零）。
- 触发/影响：若 ring/leg 属于 lane data pool，drain 释放 data pool 时 session 可能仍
  持有未 drain 的 RTCP ring/leg 指针与待读事件 → session 读已释放 pool（UAF）；若
  ring/leg 为独立分配，则缺少 session 持有引用/drain ack 协议，谁在何时释放未定义，
  且 drain 需知道还有多少 retired ring 未归还，否则泄漏。与 §4 “释放 data pool 不等
  session handle 归零”组合没有安全路径。
- 修复建议：明确 RTCP ring/retired leg 的所有权：①move ring 到 session 持有的
  refcounted 独立对象（pair_add 分配，lane 写需在 `pair remove ack` 后放弃写引用，
  session drain 完成后 release，quarantine registry 回收）；或②在 data pool 释放前
  额外等待所有 retired-leg ring lease/ack（独立“ring drain completion”，不是 session
  handle ref，不会阻塞正常 drain），保证 tail==head 或已丢弃计数后池释放；写死
  remove ack 后 lane 不再触碰该 leg/ring，session 仅能读/拷贝/推进 tail，最后一引用
  释放；补“drain + 未读 RTCP ring + session 并发 drain API” ASAN/TSAN 用例。

#### S4.2-02 — MEDIUM：coordinator fencing 未把“lease 刷新”与“独占 fence token”分离，旧 A 恢复后可能产生更高 epoch 被 lane 接受

- 证据：v4.2 §4:197-203（A 在 control wait tick/每次状态迁移刷新
  `_Atomic coordinator_epoch`（值+1 或时间戳+seq）；B 接管用 CAS 递增 epoch 获
  fencing token；后续 quiesce/remove 带 epoch；lane 校验 epoch **单调**拒绝旧 epoch；
  lease 过期后 B CAS 接管）。
- 触发/影响：若 A 刷新实现为对同一 `coordinator_epoch` 递增，B 接管后 epoch=B_n，
  停滞的 A 恢复时下一次 tick/状态迁移再递增得到 A_n+1 > B_n，lane 的“单调”校验会
  接受旧 A 的新命令（如 RESUME_LEGACY/quiesce），B 的独占权失效（旧 coordinator
  fencing 绕过）；即使 A 命令携带旧 epoch，A 刷新本身也会与 B 的 owner 状态冲突。
  lease 过期期间的双 coordinator 竞态仍可能恢复 legacy 与 B 的挂机/remove 交错。
- 修复建议：拆分字段：`lease_owner`（A/B ID 或 epoch 拥有者）+ `lease_deadline_ns`/
  `lease_seq`（仅心跳元数据）+ `fence_token`（单调、仅接管者 CAS 独占递增）。A 的
  tick 刷新只能 CAS 验证 `owner==A` 并更新 deadline/seq，绝不能递增 fence_token；
  B 接管 CAS `{owner==A, deadline expired}→{owner=B, fence_token+1}`；A 在发送任何
  命令/状态迁移前必须校验 `owner==A`（以 acquire 读），失败即自降级/停止发命令；
  lane 只接受带 `(owner, fence_token)` 的新 owner 命令并拒绝旧 owner/旧 token（覆盖
  quiesce/remove 以及 resume/enter 控制消息）；补“B 接管后 A 恢复/刷新/发命令”
  故障注入断言旧 A 全部拒绝且 B 独占完成。

#### S4.2-03 — LOW：配置/API 默认拒绝与范围校验收尾

- 证据：v4.2 §4:136-140（key-ring 默认 128 但范围 64..256，保留区合计
  quiesce/remove 24 + pair_add 16 + rtcp_generate_tx 16 + activity_query 8 +
  tx_ctl/reset_activity 32 = 96，超出配置下限 64）、§4:210-212（`max-fds-per-lane`
  默认 2048=1024 RTP+RTCP，但独立 RTCP output 每腿最多 3 fd）、§4:243-252（API
  白名单枚举+“等”未声明 default-deny）。
- 修复建议：key-ring 范围改为 96..256 或按配置比例分配保留区并使总和 ≤ 容量；
  `max-fds-per-lane` 默认/容量语义按最坏 3 fd/腿复核并纳入容量测试；API 白名单声明
  default-deny（未列出的 `switch_rtp_*`/core-media 媒体/socket API 一律拒绝或断言），
  补齐 `set_local_address`/`udptl_mode`/`enable_remote_rtcp_socket`/
  `reset_media_timer` 等现有符号并加静态 grep 门禁。

#### S4.2-04 — LOW：并发细节与锁顺序收尾

- 证据：v4.2 §1:10-24（`switch_core_media_kill_socket`、`switch_rtp_destroy` 内部调用
  `switch_rtp_kill_socket`；若每个入口都“先取 `flag_mutex`”，存在同线程重复加锁/
  死锁风险，需统一 `_locked` 内部 helper 或可重入设计）、§3:148-167（RTCP ring 仅写
  lane head release/session tail store release，未显式写 session `head.load(acquire)`
  与 lane `tail.load(acquire)`；ring 容量 1..8/lane 总内存预算未给上限）、§4:146-155
  （WAIT_RECLAIM/孤儿 completion 在 session 销毁后的回收者与触发路径未明写）、
  §4:168-169（`activity_query` 仅 8 槽，512 腿同时 timeout 触发 burst 时 BUSY/退避
  是否满足 ≤10ms 检查延迟需测试/批量策略）。
- 修复建议：统一 kill_socket/destroy 的加锁内部函数并写明锁顺序（`flag_mutex` 不
  递归，禁止持锁调用外层入口）；RTCP ring 明确双向 acquire load 伪码与 lane 内存预算
  硬上限（超限降级/拒新 pair）；指定 completion 孤儿回收者（supervisor/registry reap
  队列）与引用释放时机；为 mass timeout 场景给出 activity_query 合并/批量或测试延迟
  上界。

### 结论

**Verdict: ACCEPT WITH CHANGES**。v4.2 已关闭 S4.1-01（MPSC）、S4.1-02（控制状态
线性化）、S4.1-03（registry/handle 生命周期）等 HIGH，completion/seqlock/wake/RTCP
ring/API 白名单主体收敛，未引入新 HIGH；但 S4.2-01（RTCP ring/leg 延迟释放 vs drain
释放 pool 的 UAF 所有权缺口）与 S4.2-02（coordinator fencing 心跳/独占 token 未分离，
旧 A 可刷新出更高 epoch）为 MEDIUM 阻断项，须在阶段 1 编码前修正；其余为 LOW 配置/
锁顺序/测试细节收尾。

---

## 第四轮复核（v4.3）

复核对象：`docs/review/media-dataplane/redesign-v4.3.md`（44 行，2026-12-15；优先级
v4.3 > v4.2 > ...）。只读复核，未修改设计或源码。

### 关闭确认

| 项 | 状态 | 核对结论 |
|---|---|---|
| S4.2-01 | **已关闭** | v4.3 §1：`media_plane_leg_t` 独立 refcounted（`_Atomic int refcount`），内嵌 `rtcp_ring[cap]` 与解析/路由/统计随 leg 分配；refcount = lane active 1 + session handle 引用；quiesce/remove ack 时 lane 从 poll 表移除、active=false 并释放 active 引用，不释放仍被引用的 leg/ring；session 持 leg ref 在 remove 后安全 drain，最后引用归零才从独立 slab 释放（不依赖已释放的 lane 全局 data pool）；drain 不等待 session handle 归零且只释放非 refcounted pool；session 不 release 仅保留告警不 UAF；pair_add 失败逆序回滚/释放。SPSC ring 序明确：lane 写 payload→`head.store(release)`；session `head.load(acquire)`→读槽→拷贝→`tail.store(release)`；lane `tail.load(acquire)` 判满；满计 drop+可靠 fault bit。无悬空读/池释放 UAF 路径。 |
| S4.2-02 | **已关闭** | v4.3 §2：分离 `coordinator_heartbeat_ns`（仅当前 owner 刷新、仅用于 lease 超时）与 `coordinator_token`（独占 fencing token，初始 1）；B lease 过期/挂机后 CAS `token old→old+1` 夺取 owner；A 刷新 heartbeat 前必须校验 owner token 相等，否则丢弃；所有 quiesce/remove/pair_add/降级命令及会话控制携带 token；lane 仅接受 `cmd.token == current coordinator_token`（幂等 ALREADY_REMOVED 亦校验 generation/pair token），旧 A 命令统一 `STALE_COORDINATOR_TOKEN` 拒绝，A 无法通过刷新获得更高 token。心跳刷新与 CAS 的窄竞态即使发生也不影响独占性（命令仍按 token 拒绝）。无新分裂脑/越权恢复路径。 |

### 新引入风险检查

- 未发现新的 HIGH/MEDIUM：leg/ring 独立 refcount 与独立 slab 避免 drain 释放 data pool 后的悬空引用；pair_add 失败明确回滚；SPSC ring head/tail 双向 release/acquire 同步完整；fencing token 与 heartbeat 分离且旧 owner 无 mint 途径。
- 实现期注意（LOW/非阻断）：明确 leg 初始 refcount 构成（lane active 1 + 各 session handle 1，按每 leg 对自身 session 归属计数）及 pair 未完成注册前句柄不暴露；leg slab pool 的进程退出/上限告警策略；旧 token 命令被拒后 A 侧本地状态自降级测试覆盖。

### 结论

**Verdict: ACCEPT**。v4.3 已关闭 v4.2 遗留的 RTCP ring/leg 生命周期冲突（S4.2-01）与 coordinator fencing 分离问题（S4.2-02），无新 HIGH/MEDIUM 阻断项；其余仅为实现期 LOW 注意事项，可进入阶段 1 编码。
