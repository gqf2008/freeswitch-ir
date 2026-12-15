# 独立评审：媒体数据面 10x 方案的性能测量方法论、可复现性与鲁棒性

评审对象：`docs/review/media-dataplane/redesign.md`
辅助证据：`tools/rtp-pump-bench/bench.c`、`tools/rtp-pump-bench/README.md`、
`docs/review/rtp-pump-followup/affinity.md`、`src/switch_rtp.c`、`src/switch_core.c`
评审范围：只读；不修改设计文档或产品源码。
评审日期：2026-12-15

## 总体判断

方案的方向（真实 production-faithful 基准、双基线、1000 路 50pps 主验收、硬判据
不可事后调整）是正确的，但当前文档仍停留在“宣布口径”而非“可执行、可审计、可复现的
测量规范”。尤其缺少：真实路径的证明机制、精确的基线配置冻结、包/腿/呼叫计数口径、
CPU/ctx/syscall/p99/RSS 的平台采集定义、统计显著性规则、矩阵运行成本与可行性分级、
以及运行时鲁棒性/可观测性契约。按当前文本直接进入实现或验收，10x 结论会依赖
实现者和运行环境，无法被独立复核。

## Findings

### F1 [严重] “production-faithful” 只有原则，没有可执行 harness 与路径证明

**证据**：`redesign.md` §5 第 0 阶段（137 行）、§6（147-153 行）仅要求“链接真实
`libfreeswitch`、执行真实会话/bridge/RTP、真实 UDP socket”。仓库现有
`tools/rtp-pump-bench/README.md:3-4` 明确说明该 bench “不链接 FreeSWITCH、不读
仓库配置”，`bench.c:31-42` 是独立 socket/ring 模型。文档没有给出：呼叫如何建立
（mod_sofia 真实 UA / mod_loopback / SIPp / event_socket originate）、leg 如何桥接、
测试是否真正经过 `switch_ivr_bridge` → `switch_core_media` → `switch_rtp_read`/
`write`、如何证明没有绕过 bridge 直接调用内部数据面接口。§6:152 的“验证输出包与
legacy 的 payload/header/DTMF/RTCP 一致性”也没有 oracle 的范围、采样率与判定规则。

**影响**：stage 0 的核心交付物无法验收；基准可能无意中测到近似微基准或半条路径，
得到“10x”但没有证明生产路径受益；独立评审无法复现结论。

**建议**：在代码实现前冻结 harness 规格：明确呼叫建立/桥接拓扑、最小 FreeSWITCH
配置模板、必须经过的函数链与可观测证据（例如 fast-path 包计数、legacy 路径计数、
会话线程唤醒/读帧计数），并设置“路径证明失败即判基准失败”。链接检查必须验证
`libfreeswitch` 动态库确为目标构建（ldd/otool + 构建 commit/checksum），禁止用
standalone 模型产出验收数字。oracle 需明确检查项（payload 字节、SSRC/seq/ts/PT、
marker、DTMF、RTCP 位置与内容）及采样/穷举规则。

### F2 [严重] 三基线定义不完整，未冻结可复现配置，且“同时报告”有歧义

**证据**：`redesign.md` §6:145-153 只给了 `legacy-ticking` /
`legacy-no-tick` / `new-dataplane` 的一句话描述。实际 FreeSWITCH 行为受
`switch.conf` 的 `rtp-pump-threads`、`rtp-pump-mode`、timer/softtimer、日志、
事件 socket、channel 变量 `rtp_notimer_during_bridge`
（`src/switch_rtp.c:2482-2513`、`src/switch_core.c:2359-2378`）等多处配置影响；
`legacy-no-tick` 究竟是全局 notimer、每 channel 变量，还是 `rtp-pump-mode=relay`
未说明。文档也未要求三基线使用同一 commit、同一编译器/优化参数和同一套配置差异。
“基线（全部同时报告）”表述既可理解为“报告在一起”，也可能被实现为同时运行，
后者会互相争抢 CPU/端口并污染测量。

**影响**：不同人跑出的“legacy 基线”可能相差数倍；基线可被无意调优/调差；
“同时运行”会引入噪声并违反公平性。

**建议**：正文固定一个基线配置矩阵（文件 + 精确参数 + 差异仅限被测量开关），
声明三列必须来自同一构建产物/commit/编译参数；明确 `legacy-ticking` 的 timer
interval、pump 关闭、日志级别、event_socket/mod 配置、codec/bridge flags；
`legacy-no-tick` 明确启用方式并确认不是“新数据面专用”的旁路。基线必须**顺序/
交错**运行（或分时独占），不能同时跑；文档写明“同时报告”指结果表三列并列而不是
进程并发。基线运行需有 smoke/路径断言和构建指纹。

### F3 [严重] 发送端隔离不等于排除其干扰；旧 bench 的发送端已显示瓶颈与未使用参数

**证据**：`redesign.md` §6:152 只说“发送端 CPU 不计入 FS 进程”。旧
`bench.c:342-472` 的 sender 是单线程，按腿循环 `sendto` + `nanosleep`（410-460 行），
`--sender-threads` 参数在 `bench.c:1366-1368` 被解析但从未使用（`cfg.sender_threads`
初始化于 1331 行但 sender_main 不使用）；README:121-123 也承认单发送线程可能低于
目标速率。5000 路 × 100pps/方向 = 至少 50 万 pps/方向的发送负载，单线程用户态
pacer + 每包一次 syscall 很可能成为瓶颈。设计未要求记录 sender `actual_pps`、
发送错误、发送端 CPU/核占用，也未定义 loopback 内核路径与默认 socket buffer
（旧 bench 未设置 `SO_RCVBUF`/`SO_SNDBUF`，见 `bench.c:478-530`）。

**影响**：发送端达不到目标负载时，接收端数字对应更低 offered load，可能“看起来
更快”或掩盖丢包；发送端 CPU 虽不计入 FS 进程但仍会抢占 CPU、导致接收端调度抖动；
loopback 没有真实 NIC/RSS/中断/softirq 分摊，UDP 内核拷贝成本归属不清晰，不能直接
外推生产容量；默认 buffer 在高 pps 下产生非产品原因的丢包。

**建议**：明确发送端是多进程/多线程、按腿分片并绑定到独立核/配额，记录 sender
CPU、actual_pps、sent/errors；把“actual_pps 与目标偏差（例如 ≤1-2%）及 sender
errors=0/计数已知”设为有效运行前置条件，未达标运行作废，不能只当作 note。
明确并记录 `SO_RCVBUF`/`SO_SNDBUF`、`net.core.rmem_*`/macOS maxdgram 等系统参数；
报告 sender/receiver/kernel 的 CPU 归属口径。若验收依赖 Linux，建议增加 netns/veth
或真实 NIC 的确认性场景，并明确 loopback 结果的使用边界；修复或移除未使用的
`sender_threads` 参数，避免虚假能力。

### F4 [严重] 计数口径未定义：呼叫/腿/会话/方向、RTCP/DTMF/empty/record 是否入分母

**证据**：`redesign.md` §6:157 写“100/1000/5000 路，双向音频”，§6:164 写
“`cpu_us_per_pkt = FS 进程总 CPU / RTP 包数`”，§6:166 还有“包计数方向、RTCP、
empty/drop”；但全文没有定义“路”等于一个呼叫还是两个 channel/leg，也没有区分
RTP UDP socket（每腿一个）与双向流；§6:158 只说 “G.711 172B payload relay”，
没有说明 10ms ptime 下的包长。`bench.c` 的 `legs` 是每腿一个 UDP socket 且只有
单向收包（`bench.c:478-530`、`sender_main`），与 production bridge 的每呼叫两腿、
每腿收发双向、外加 RTCP 不同。

**影响**：未定义清楚时，“1000 路”的 socket/线程/包数可相差 2-4 倍，10x 判据的
分子分母都不可比；RTCP/DTMF/empty/record 包若计入或不计入分子分母，会系统性改变
`cpu_us_per_pkt`（例如 RTCP 生成消耗 CPU 但包数极少）；10ms ptime 若仍用 172B
总量，则实际带宽和包长错误。

**建议**：在文档中加入术语表并冻结：call、channel/leg、RTP session、UDP socket、
RTCP socket 的对应关系；明确 1000 路是 1000 个桥接呼叫（2000 腿）还是 1000 腿，
以及端口/线程/FD 预算。固定分母为“测量窗口内 FS 成功接收的 RTP 数据报（按单方向
计数，并同时单独报告发送包数）”，或明确双向合并规则；RTCP、DTMF/RFC2833、
empty/CN、录音 tap 写入、控制事件分别列出计数，并定义是否进入分子/分母（建议
主指标只计媒体 RTP 收发，其他单列且不可混入）。明确 G.711 ptime：20ms 对应
160B payload/172B total，10ms 对应 80B payload/92B total（或明确所用 codec 参数）。

### F5 [严重] 测量窗口、启动/teardown、warmup 与 idle 语义未定义

**证据**：`redesign.md` §6:160 只写“每档 4s load + 10s idle，至少 5 次重复”。
未说明：呼叫建立/SIP 握手/线程创建/路由注册是否计入；是否丢弃前 N 秒 warmup；
teardown/挂机/线程 join 是否计入；`cpu_us_per_pkt` 是否包含 4s 之外的排空时间；
“idle”是呼叫已拆除（所有实现都接近 0，测试无意义）还是呼叫保持已桥接但无 RTP
（legacy ticking 仍按每会话 50Hz 唤醒，才有 README:165-169 的 1.58 核现象）。
旧 bench 的 README:100-112 显示 load 窗口含 0.35s drain，且 `cpu_s` 在
`stop_receivers()` join 之后才快照（`bench.c:1146-1153`），idle 的 CPU 与
ctx 又使用不同边界（`bench.c:1176-1188`）；生产 harness 若照搬会产生不可比口径。

**影响**：4s 短窗口下启动/连接建立/线程创建/teardown 可显著扭曲 CPU 和 p99；
idle 若定义为拆呼叫，new/legacy 都会接近 0，无法验证“idle 低 CPU”目标；p99
包含建链抖动或被不同阶段混合。

**建议**：定义统一生命周期阶段：setup（建立呼叫、注册 leg、线程启动）→ warmup
（丢弃前 X 秒，X 需覆盖 RTP 流稳定和线程就绪）→ steady load（固定 N 秒，CPU、
包、丢包、延迟只统计此窗口）→ teardown（单独报告 CPU/耗时/失败率）。明确 CPU
快照和包计数使用同一时间窗口（通过计数器 epoch/显式 reset），不要快照后再 join
导致窗口交叉。明确 idle 场景为“所有呼叫保持建立/桥接、静默无媒体”，并单独列出
lane poll timeout 等 idle 唤醒参数；如同时测试拆呼叫后的 idle，另列一项并说明。

### F6 [严重] CPU/ctx/syscall/RSS 指标的平台采集方式缺失，且 macOS 与 Linux 不可直接混用

**证据**：`redesign.md` §6:164-167 只列指标名，未给采集手段。`affinity.md:42-45`
指出 Mach/`getrusage` CPU 时间是“在核上的墙钟”，P-core/E-core 布置与频率会使
相同代码的 CPU 秒变化；`README.md:104-112` 与 `affinity.md:259-265` 指出 Darwin
上线程阻塞唤醒记为 `ru_nivcsw`、`ru_nvcsw` 为 0，且只有在 join 线程后
`getrusage(RUSAGE_SELF)` 才完整——真实 FS 进程运行期间不能 join 线程，因此
Darwin 上用旧 bench 方式测 live FS 会低估/不完整统计上下文切换。`affinity.md`
还确认 macOS 无受支持的绑核（`KERN_NOT_SUPPORTED`，73-105 行）。设计 §6 的
`syscall/pkt` 在旧 bench 中完全没有计数器实现；RSS 未定义取样点、峰值/稳态、
每路归因，且 Linux `/proc` 与 macOS `ru_maxrss` 单位不同。

**影响**：同一台机器上重复测量可差 12.35–28.67 µs/pkt（`affinity.md:224-233`），
没有平台采集定义时，10x 判据在 Linux 与 macOS 上不可复核；ctx/syscall 数字若
用不同工具统计会被误比较；RSS 无法证明“比旧 34-68KB/腿 工作集下降”。

**建议**：为每个指标写死平台采集器与单位：
- Linux：`/proc/<pid>/stat`、`/proc/<pid>/task/*/stat`、`schedstat`、`perf stat`
  （cycles/instructions/context-switches/cpu-migrations/syscalls，或 eBPF），
  `VmHWM`/`VmRSS`/smaps_rollup；说明 `perf` 开销是否影响吞吐并要求单独校准。
- macOS：`proc_pid_rusage`/`thread_info` 取 CPU；ctx 若无法在线完整统计，明确标注
  “不可用/仅近似”或使用 dtrace 方案，禁止把 Darwin 计数与 Linux 直接比较；
  syscall 使用 dtrace 且说明开销；RSS 用 `ps`/Mach task 基本信息。
- 明确 CPU 分项（utime/stime 或 user/system）、采样窗口、`%core/leg` 的 1 core
  = 100% 定义、`cores_per_leg = cpu_s / load_wall / active_legs`；5000 路所需核数
  若为线性外推必须标注 projection，不能与实测同列。CPU 频率/thermal/负载基线需
  作为有效运行条件记录。

### F7 [主要] 丢包/乱序/重复与 p99 延迟没有可测量定义，零基线使判据近乎空洞

**证据**：`redesign.md` §6:166 列出 p50/p99/p999，但全文未定义延迟测量点
（socket 入队→出队？send→recv？sender→receiver 端到端？）、时钟域、样本量、
跨重复如何聚合；旧 `bench.c` 没有延迟测量。§6:176 要求“丢包/乱序/重复不高于
基线”，而 README:155-156 在 loopback 上测得 `seq_gaps/out_of_order/dup` 全为 0；
旧 `count_seq()`（`bench.c:236-261`）在发送端丢包、内核 UDP 丢包、接收端处理延迟
之间不做区分，且不读 socket drop 计数。设计中 `relay+record` 的延迟与丢包也未
单列。

**影响**：p99 在不同实现/测量点下不可比；若基线为 0，则“不高于基线”任何新实现
掉 1 个包即失败，或者被忽略为“与 0 相当”，两者都不具备统计意义；丢包原因无法
定位是 sender、内核 buffer 还是新数据面队列，无法支撑“丢包不劣化”结论。

**建议**：定义延迟测量点（建议同机 monotonic 时钟，在接收线程入口与发送完成
之间打点，并单列 sender 排队/发送延迟；若测端到端需说明 RTP payload/头扩展的
承载方式），明确直方图/水库采样、每运行 p99 后跨运行取中位数（或合并原始样本），
p999 的最小样本量。定义丢包口径：sender sent − receiver received（按腿）、
序列间隙、内核 UDP drops（Linux `/proc/net/snmp`/`/proc/net/udp`，macOS
`netstat -s`）、数据面队列 drops 分层报告；要求 sender errors=0 才能下结论。
补充受控丢包/突发/队列饱和场景（例如 Linux netem 或可配置发送突发），否则
“不高于基线”只在无压力 loopback 上成立。

### F8 [严重] 硬验收判据存在统计不显著、逻辑重复、内部矛盾与“失败即停”歧义

**证据**：`redesign.md` §6:169-178：
1. 判据 1（`cpu_us_per_pkt` 对两基线均 ≥10x）与判据 2（`cores_per_leg` 对两基线
   均 ≥10x）在包率/腿数相同时基本是同一比值的重复，不是独立门槛；
2. 要求同时击败 `legacy-ticking` 与 `legacy-no-tick`，而 README:153 显示
   no-tick 比 ticking 快约 2.2x（12.8 vs 27.7 µs/pkt），no-tick 是实际绑定基线；
   该意图可以，但需要明确且用同口径验证，不能用旧 standalone 数字代替；
3. §6.4 要求 `relay+record` 设同等目标，但 §2:38 明确“录音 tap 作为后续阶段单独
   评估”、§5 第 3 阶段才做录音 tap，且 §6.4 未定义“同等目标”的基线；
4. 只要求“至少 5 次重复”，未定义噪声处理（README:159-161 明确建议 <15% 视为
   噪声；`affinity.md` 同配置 30 次实测 12.35–28.67 µs/pkt，loadavg 2.9–5.5）、
   置信区间/中位数/min-max/配对交错顺序/异常运行剔除规则，也未规定测试机必须
   空闲（`affinity.md:24-31` 是带其他 FS/zig/TSAN 负载的笔记本）；
5. “未达标即判失败并输出成本拆分”没有说明是矩阵首轮失败即停还是完整有效矩阵后
   判定，未定义哪些运行算有效（负载不足、丢包超阈值、loadavg 超阈值是否作废重跑）。

**影响**：同一实现可能在噪声下随机通过或失败；绑定基线的难度被低估；录音阶段
和首期验收互相矛盾，开发无法确定阶段 1 是否需要录音；判据 1/2 重复可能给人
“多重独立证据”的错觉；无效运行若不剔除会污染结论。

**建议**：把验收协议写成独立、预注册文档：指定测试机/OS/空闲条件（例如 loadavg
阈值、禁用后台；Linux 建议固定 governor/cpuset）、交错轮换顺序、重复次数
（建议至少 9 次或按置信区间自适应）、统计量（中位数、IQR、min-max、95% CI）
与通过条件（例如中位数比值 ≥10 且 CI 下界 >10，且所有有效运行满足 offered-load/
丢包有效性门槛；同时报告用户态/系统态 CPU 与 syscall 占比，说明是否受内核成本
地板限制）。合并/重构判据 1 与 2（或明确 2 是核数归一化检查）。解决
`relay+record` 阶段矛盾：要么从首期硬判据移除并设为后续阶段门槛，要么在首期真正
实现录音 tap 并定义其基线/文件 I/O 成本/“同等目标”含义（建议同时区分媒体面增量
与总 CPU）。明确“失败即停”的触发层级、无效运行处理、证据保留和 Owner 变更留痕。

### F9 [主要] 负载/场景矩阵不完整且运行成本与可行性未评估

**证据**：`redesign.md` §6:155-160 矩阵为 100/1000/5000 路 × 20/10ms ×
relay/relay+record/churn + oracle，4s load + 10s idle，至少 5 次重复。未定义：
`churn` 的 re-INVITE/PT 变化/挂机速率、并发比例、时长与判定；跨 lane 场景与 lane
数/腿分配记录；same-lane vs cross-lane 分别报告；fallback（非 eligible、re-INVITE
mid-call）场景；RTCP/DTMF/empty 的 oracle 场景；链路丢包/抖动/突发。按最基本组合
计（3 路数 × 2 ptime × (relay+record+churn+oracle) × 3 基线 × 5 次 ≈ 360 次），
每次至少 14s 已约 1.4 小时，尚未计 1000/5000 路呼叫建立、SIP 信令、端口/FD 资源、
5000 路 × 100pps/方向的高 pps、10s idle 的 ticking CPU、录音磁盘写入与清理；在
笔记本或普通 CI 上不可控，甚至可能因资源上限得到无效数字。5000 路若按一呼叫两腿
计是 10000 个 RTP 会话（再加 RTCP 端口），与旧 bench 的“legs=socket”语义完全不同。

**影响**：矩阵名义完备但无法按时/按资源跑完，团队会截断或跳过场景；缺失跨 lane/
fallback 使阶段 1 的主路径之外没有回归；churn 无量化则“无泄漏/UAF/死锁”无法判定；
5000 路压力档可能因环境不可行而污染结论。

**建议**：将矩阵分级并在文档给出每级目标与运行时间/资源预算：
- 首期 gate（可执行、必须全跑）：100 路正确性/oracle + 1000 路 50pps/方向
  relay 对三基线；明确每运行超时、端口范围、FD/线程上限和机器要求。
- 诊断/压力档（分级、可减少重复但需报告次数）：5000 路、10ms ptime、
  relay+record、churn；设置资源可行性前置检查，环境不满足时明确标记 skipped，
  不得伪装成通过。
- 明确 churn 参数（如每 X 秒对 Y% 呼叫 re-INVITE/切 PT/挂机，持续 N 秒），
  泄漏判定（稳态 RSS 斜率/上下界、ASAN/TSAN 独立于性能运行、不把 ASAN 数字
  混入吞吐验收）。
- 增加 same-lane / cross-lane 拆分与 lane 数固定/记录；增加 RTCP/DTMF/empty
  与 fallback 场景；明确录音格式、文件路径、I/O 模型与磁盘要求，避免磁盘成为
  隐藏瓶颈；oracle 建议独立小规模穷举运行并由确定性种子驱动。

### F10 [主要] 旧 standalone 数字只能诊断，但设计仍用它支撑根因结论

**证据**：`redesign.md` §1:9-17 引用“19.3–20.6 µs/包，旧 notimer 12.8 µs/包”
并断言“（当前设计）必然慢于旧 poll/recv 线程模型”；§2:33 与 §6:153 又说明旧
数字仅诊断、不作验收基线。`tools/rtp-pump-bench/README.md:3-4` 明确该 bench
不链接 FS，`bench.c:31-42` 只模型化 socket recv + ring/condvar，没有会话线程
RTP 解析、bridge、codec、媒体 bug、生产 100ms lane timeout 等；`affinity.md:
451-456` 也承认绝对数字会高于/偏离真实路径。

**影响**：把诊断模型数字当作架构根因证据有过度推断风险；生产真实基线的瓶颈
可能不同（例如内核 syscall、bridge 锁、codec 路径），导致过早锁定 lane 直转方案；
若旧数字被评审引用进验收，会违反“仅诊断”的声明。

**建议**：将 §1 的因果判断改写为“待 stage 0 production-faithful 基线验证的假设”，
并在基准报告模板中强制把旧 standalone 结果标记为 `diagnostic-only`、与验收表物理
分开；明确 stage 0 完成后若真实瓶颈与假设不符时的回退/复审流程。保留旧 bench
时补充其模型偏差清单（sender 单线程、未使用 sender_threads、无 syscall 计数、
loopback 无网络损伤、生产 poll timeout/ring 差异）。

### F11 [主要] 配置热更新语义缺失

**证据**：`redesign.md` §4:124-130 只列出 `rtp-dataplane=off|relay|auto`、
`rtp-dataplane-threads=auto|N`、`rtp-dataplane-batch=16`；全文未说明 reload 时
如何生效。设计同时强调动态回退和 lane 分配策略（§3.2:87-98），却未定义修改
threads/mode/batch 时对在途呼叫、lane 线程、leg 映射和录音 tap 的处理。

**影响**：运维热改配置可能导致呼叫中断、leg 指向已销毁 lane、线程数泄漏或配置
静默不生效；问题在高负载下才暴露。

**建议**：定义明确的重载契约：哪些参数可在线生效（需 quiesce/drain/迁移 leg），
哪些必须重启（例如线程数变化，返回明确错误/日志），哪些“接受但暂不生效”；重载
流程要有原子校验、旧/新 generation 切换、失败回滚和 rate-limited 日志；提供
reload 测试（带活跃呼叫与 churn）。

### F12 [严重] lane 过载/背压、队列满与 packet pool 耗尽没有策略

**证据**：`redesign.md` §3.1:72-80 使用 lane packet pool 和跨 lane SPSC TX
队列，§3.2:96 要求“热路径不可 sleep/阻塞”，但全文没有队列深度、水位、满时
行为、packet pool 耗尽、跨 lane 目标慢、record sink 慢/磁盘回压、RX 突发
处理策略。§6 也未要求统计这些队列的 drops/水位。

**影响**：队列满/内存池耗尽时行为未定义，可能无界排队导致内存膨胀和尾延迟，
或静默丢包且无法归因；跨 lane 拥塞时快路径违反“无锁/无阻塞”约束；录音磁盘慢
可能拖垮 lane 或悄悄丢录音。

**建议**：为每类队列写死容量、水位、准入/丢弃策略（例如 drop-newest/oldest、
按 leg 限额、溢出计数与采样事件），明确热路径永不阻塞且丢弃可观测；packet pool
需有低水位告警及“分配失败时显式 drop 并计数”；跨 lane 与同 lane 分别统计排队
延迟/深度/drops；record sink 使用独立有界队列和明确慢盘策略，不允许反压 lane。
在验收中加入 2x 过载、跨 lane 慢消费、磁盘慢/满场景，并把队列 drops 单独列入
结果而非只看最终丢弃。

### F13 [主要] 控制面 mailbox/quiesce 超时、错误恢复与 lane 故障监督缺失

**证据**：`redesign.md` §3.2:87-98 只描述 route_add/route_remove、quiesce 确认、
generation、refcount、控制邮箱串行执行；没有 ack 超时、邮箱满、lane 线程阻塞/
退出、socket send/recv 错误、部分发送（sendmmsg 返回部分结果）、ICMP/端口不可达、
控制事件队列满等处理。§3.2:93 只说 socket 错误写入控制事件队列。

**影响**：若 lane 阻塞或崩溃，session 线程 quiesce 等待可能死锁挂机/re-INVITE；
控制邮箱满时若丢弃 route_remove 会导致 fd/leg 生命周期错误（延续 CWE-672 类问题）；
错误日志/事件可能风暴式淹没控制面；没有 lane 监督时无法自愈或安全降级。

**建议**：规定所有控制命令的 ack/超时与失败路径（超时后强制回退/失败挂机并记录），
route_remove/挂机命令优先级与不可丢弃/背压语义（必要时允许 session 线程等待但
必须有界和告警）；lane 线程定期更新时间戳/心跳，异常退出或长时间无进展时触发
leg 失效/回退与单次告警；定义 socket 错误分类（永久/瞬时）、重试/恢复/回退策略
和计数；控制事件队列满时的合并/降级规则；补充故障注入与 ASAN/TSAN/churn 测试。

### F14 [主要] 统计重置、指标导出与日志限速没有设计

**证据**：`redesign.md` §3.1:82 提到“统计读取走控制面快照”，§3.3:103-105 依赖
快照里的 last_rx/last_tx 做超时，§3.2:93 提到控制事件上报；但未定义统计字段、
单位、64 位宽度/回绕、跨 lane 快照一致性、leg 迁移/回退时计数归属、重置 API 与
epoch（基准需要零点对齐），也没有日志限速策略。§6 只从外部基准角度看指标。

**影响**：基准很难把 CPU/包计数窗口与数据面内部计数器对齐；生产无法定位丢包/
回退/超时根因；热路径或错误路径打日志会直接破坏 p99 与吞吐；超时检测可能因
快照陈旧或重置竞态误判断路。

**建议**：冻结最小统计 schema（每 lane/leg 的 rx/tx 包与字节、各类 drop、队列
深度/水位、控制队列深度、last_rx/last_tx、回退原因计数、quiesce 时长、reset
epoch），定义为 64 位单调或显式 reset 语义；提供 API/event_socket 命令输出 JSON，
基准先 reset 再在同一 epoch 取快照；错误/回退日志走控制面 token-bucket 限速
（每状态迁移一次 + 周期汇总计数），热路径禁止直接日志；补充可观测性验收项。

### F15 [主要] 缺少一键复现脚本、JSON 输出与失败证据规范

**证据**：`redesign.md` §6:160 只要求记录 host/OS/loadavg/编译参数/commit；
`tools/rtp-pump-bench/` 只有 `bench.c`、`Makefile`、`README.md`，没有矩阵脚本、
JSON 输出或主机元数据采集脚本；`affinity.md:58-65` 的矩阵驱动位于 `/tmp`，未入
仓库。设计未指定任何可复现命令、输出 schema、退出码、失败产物目录。

**影响**：所谓“本机可复现”依赖人工记录；不同人/不同时间无法证明跑的是同一配置；
失败时缺少原始数据（实际 pps、drop、loadavg、perf、日志），无法审计“失败即停”。

**建议**：在仓库内提交 benchmarks 目录与一键入口（如 `run-bench.sh` + runner +
oracle + 解析器），固定：
- 构建/链接校验、配置模板、端口分配、FD/ulimit、超时与清理；
- 主机元数据（OS/kernel/CPU 拓扑/governor/频率策略/loadavg/系统 sysctl/commit/
  编译 flags/二进制 checksum）与每运行 sender actual_pps/sent/errors；
- 结构化 JSON（每次运行原始记录 + 汇总判定 + 有效/无效原因）和人类可读表；
- 失败证据：非零退出信号、保留日志/stdout/stderr、失败运行的 perf/sched/丢包
  计数、必要时受限 pcap 与堆栈；禁止静默重跑覆盖失败记录；
- 预注册的基线 JSON 入库作为对照，验收脚本自动校验判据并返回明确退出码。

### F16 [主要] macOS/Linux 平台验收策略未定

**证据**：`redesign.md` §7:188-189 仅把 syscall 差异和噪声列为“待评审点”；
§4:132-133 提到 Linux 绑核后续评估、macOS affinity 通常不可用。
`affinity.md:73-105` 实测 macOS `thread_policy_set` 返回
`KERN_NOT_SUPPORTED`，`affinity.md:259-265` 说明 Darwin ctx 计数不可比；
README:28-36 还记录了本机 SDK/linker 环境差异。设计没有指定验收以哪个平台为准，
也没有要求每个平台独立跑基线。

**影响**：macOS 笔记本上的 10x 可能不代表 Linux 生产（epoll/recvmmsg/sendmmsg、
绑核、cpuset、频率治理不同），反之亦然；跨平台混用数字会产生不可比结果；
syscall/pkt 在 macOS 上难以测量，可能被忽略或伪造。

**建议**：在验收文档中明确主验收平台（建议 Linux 服务器/空闲物理机，若产品首要
平台是 Linux）以及 macOS 的支持性验证策略；每个 OS 必须独立构建、独立跑三基线、
独立记录噪声，禁止跨 OS 对比绝对数字。明确 macOS 无绑核/ctx 限制与接受的替代
统计（中位数/区间、per-thread CPU）；Linux 规定 governor/cpuset/turbo/irqbalance
等环境控制，并使用 `perf stat` 提供 syscall/ctx/migration/cycles/instructions
证据。

## Verdict

**ACCEPT WITH CHANGES**

方向与硬验收意图可以接受，但当前规范不足以支撑可证伪、统计有效、可复现的 10x
验收，也缺少运行时鲁棒性契约；首期必须先补齐以下修改项后再进入实现/验收。

## 首期必须修改项（阻塞）

1. **冻结基线配置与对比协议**：给出三基线精确配置/差异（同一 build、同一 commit、
   同编译参数）、顺序/交错运行规则、路径证明与构建指纹检查；明确“同时报告”不是
   并发运行；禁止用旧 standalone 模型数字作为验收或根因定论。
2. **冻结全部计数与测量口径**：call/leg/RTP session/UDP socket 定义，1000/5000
   路对应关系，单/双向与包分母，RTCP/DTMF/empty/record 的计数归属，20ms/10ms
   G.711 包长；明确 setup/warmup/steady/teardown/idle 阶段与 CPU/包快照同窗口规则；
   idle 必须定义为保持建立、静默无媒体。
3. **冻结指标采集与平台策略**：CPU（user/system、utime/stime、频率/P-E）、
   ctx/syscall（Linux perf/eBPF，macOS 可测范围或标注不可用）、RSS（峰值/稳态/
   每路）、p50/p99/p999 测量点与聚合、`%core/leg` 与 5000 路 projection；
   sender 多进程/多线程、actual_pps/errors 有效性门槛、socket buffer 与系统
   参数记录；明确主验收 OS 与每 OS 独立基线。
4. **重写统计验收判据**：预注册空闲条件/重复次数/交错顺序/中位数与置信区间/
   有效运行剔除规则；合并或澄清重复的 cores 判据；给出 10x 对两基线（绑定
   no-tick）的统计显著判定；解决 `relay+record` 与 §2/§5 的阶段矛盾；明确
   “失败即停”层级与证据保留。
5. **补齐运行时鲁棒性规格**：队列满/packet pool 耗尽/背压与 drop 策略及计数、
   control mailbox/quiesce 超时与 lane 故障监督、socket 错误恢复/回退、配置
   热重载语义、统计 reset/epoch 与观测 schema、错误日志限速。
6. **提交一键可复现基准工具**：仓库内脚本/矩阵驱动/JSON schema/主机元数据/
   sender offered-load 校验/oracle/失败证据与退出码；矩阵按首期 gate 与压力诊断
   分级并给出合理运行时间/资源预算；补 same-lane/cross-lane、fallback、churn
   参数与丢包/过载压力场景。

## 限制

本次为只读文档与方法论评审，未修改设计或源码，未运行新的基准测量；引用的数值
来自 `tools/rtp-pump-bench/README.md` 与 `docs/review/rtp-pump-followup/affinity.md`
中记录的历史结果。

## 第二轮复核（v2）

复核对象：`docs/review/media-dataplane/redesign.md` v2（287 行，已按第一轮意见修订）。
方法：逐条对照第一轮 F1..F16 核对 v2 §1–§11；仍为只读评审，未运行新基准。

### 逐条状态

| Finding | 状态 | v2 证据与残余问题 |
|---|---|---|
| F1 production-faithful harness / 路径证明 | **部分关闭** | §9.1:219-235 已要求 `tools/media-plane-bench/`、链接真实 `libfreeswitch`、真实 session/bridge/switch_rtp、运行时路径证明（FAST_RELAY/lane 计数增长、会话线程无媒体帧读、legacy 走原读路径、真实 UDP）、动态端口和 JSON/CSV/失败证据。仍缺具体可执行规格：真实呼叫建立拓扑（mod_sofia/mod_loopback/event_socket/SIPp）、必须经过的 bridge/媒体函数链、证明断言的具体实现点/计数器名、动态库身份校验（ldd/otool + commit/checksum）以及失败证据字段清单；尚不能仅凭文档验证 harness 不会绕过 bridge 或误连旧构建。 |
| F2 三基线定义/公平性/隔离 | **部分关闭** | §9.1:232-235 明确配置冻结逐项记录、每 run 隔离（不同时跑）、warmup、5 次 median/min-max、loadavg/噪声超阈值标记无效，消除了“同时运行”歧义。仍只是类别名而非冻结的具体参数表：`legacy-ticking` 的 timer interval/其余 timer 与日志/event_socket/mod 配置、`legacy-no-tick` 的启用方式（全局 notimer / channel 变量 / `rtp-pump-mode`）、三基线必须同一 build/commit/编译 flags/二进制 hash 未写成约束。 |
| F3 发送端隔离与干扰/loopback | **部分关闭** | §9.1:226-228 要求 sender 独立进程、校验 actual pps/errors/CPU/socket buffer、未达标 run 丢弃、删除无效 `--sender-threads`。仍缺：sender 多进程/多线程分片与 CPU 配额/绑定要求（单线程在 2000 legs×100pps=200k pps 或 10ms 档能否达标未证明）；loopback 无 NIC/softirq/中断成本、kernel 拷贝归属与生产网络外推边界；SO_RCVBUF/SNDBUF 与 OS UDP 丢包计数如何记录；受控丢包/抖动场景仍缺。 |
| F4 计数/方向/包类型/腿-呼叫定义 | **部分关闭** | §9.2:236-249 已定义 `call=bridge pair（两腿）`、`leg/RTCP socket`、1000 calls=2000 legs、packet 排除 RTCP/DTMF/empty/控制包、矩阵 1000 calls，改进明显。仍缺关键分母定义：`cpu_us_per_pkt` 的 packet 是“接收包”还是收发双向包（2000 legs×50pps 单向=100k RX pps，收发都算=200k）；“FS 处理”是否含发送失败/丢弃；10ms ptime 的 G.711 包长未给出（20ms 已写）；`N 路核数` 中“路”与 call/leg 混用；RTCP/DTMF 单独计数但未说明是否进入主分子 CPU 分母。 |
| F5 测量窗口/启动-teardown/idle | **部分关闭** | §9.2:243-245 已排除 warmup（首包后稳定期）、启动/teardown 单列、CPU 采样含 FS 全进程线程与内核时间并排除 sender。仍缺：warmup 精确时长/如何判定稳定、计数零点如何与内部计数器 reset 对齐（是否同一 epoch）、teardown 是否绝对不计入 `cpu_us_per_pkt`；**idle 语义仍未定义**——是呼叫保持建立/桥接但静默（legacy ticking 仍有每会话 50Hz 唤醒）还是已拆呼叫（两者近似 0），不定义则 10s idle 指标不可复核；lane poll timeout 等 idle 唤醒参数未列。 |
| F6 CPU/ctx/syscall/RSS/p99 平台采集 | **部分关闭** | §9.2:243-249 增加了平台来源（Linux `/proc`/cgroup、macOS `proc_pid_rusage`）并列出 syscall 种类、RSS、p99、丢包来源。仍不足：未给采样工具/命令（Linux perf/eBPF 还是 /proc？macOS dtrace？perf 开销是否计入？）；**macOS 上用 `proc_pid_rusage` 不能取得 ctx 计数、live 进程用 `getrusage` 又不完整**（第一轮引用的 `affinity.md:259-265` 已证明），v2 宣称“ctx…均有平台采集定义”与既有证据冲突，需明确 macOS ctx 不可用/替代口径；RSS 峰值 vs 稳态、单位（Linux KB/macOS bytes）、每腿归因；p99 测量点/时钟/聚合；CPU 频率/P-E 核/去噪与有效性条件仍只靠平台校准门禁未细化。 |
| F7 p99 延迟与丢包/乱序/重复 | **部分关闭** | §9.2:249 必报 p50/p99/p999 与丢包/乱序/重复；§9.3:259 用可执行 oracle 替代“丢包不高于基线”，§10:262-276 增加乱序/重复/丢包注入、畸形包、queue full/EAGAIN 等对抗测试，解决了原判据空洞问题。仍缺：p99 的测量点（socket 入口→send 完成？sender→receiver 端到端？）、单调时钟/同机假设、样本量（p999 最小包数）、每 run 还是跨 run 聚合；“无丢包”主目标的统计容忍/有效窗口、kernel UDP drop 不分层归因、性能场景下过载丢包阈值仍不明确。 |
| F8 统计验收/判据/record 矛盾 | **部分关闭**（record 子项**已关闭**） | 好的改进：§2.2/§8/§9.3 明确录音/媒体 tap 首期强制 legacy、阶段 3 单列“同等目标”，**原 record 阶段矛盾已关闭**；§9.3:250-260 增加平台校准门禁与不得静默降标；§9.1 5 次 median/min-max 与噪声无效规则。仍不足：没有置信区间/IQR/统计显著性规则和具体噪声/loadavg 阈值，5 次重复相对 `affinity.md` 观察到的 12.35–28.67 µs/pkt 离散仍不够；运行顺序只要求隔离、未要求交错轮换以抵消漂移；“cpu_us_per_pkt/cores_per_leg 提升 ≥10x”未明确二者是否独立（同包率下基本是同一比值）；“失败即停”未说明首轮即停还是完成有效矩阵后判定、哪些运行算有效及证据保留；record 的“同等目标”仍未定义基线/文件 I/O 成本口径。 |
| F9 矩阵/场景/运行预算 | **部分关闭** | §9.2:247-249 把主验收定为 1000 calls（2000 legs, 50pps, 20ms），诊断档 100/500/2000 calls、10ms、churn、relay+record（阶段 3 单列），并要求同 lane 比例/batch 统计；§11 阶段 0 评估运行预算，避免 360 配置盲跑。仍缺可执行预算/可行性门槛：各档运行时长/重复次数/超时/资源（FD、端口、内存、磁盘）上限未给；churn 只列名字，re-INVITE/PT/挂机比例、速率、持续时间、泄漏判定未定义；5000 calls 从矩阵改为 2000 calls 压力档需确认是否满足原 5000 路目标（Owner 决策）；fallback/非 eligible 流、RTCP/DTMF 压力、受控网络损伤仍无性能场景（仅 correctness 注入）；10ms ptime 包长未定义。 |
| F10 旧 standalone 数字与根因结论 | **部分关闭** | §9.1:235 明确旧 12.8/19–20 µs 仅诊断、不作验收；但 §1:6-11 仍写“必然慢于旧 poll/recv 线程模型”，继续用未链接 FS 的旧模型支撑根因定论，与“仅诊断”要求矛盾。需改写为待 Phase 0 真实基线验证的假设，并在报告模板中物理隔离 diagnostic 与 acceptance。 |
| F11 配置热更新 | **未关闭** | §7:193-206 列出配置项并加 `rtp-pump-*` 互斥校验、`rtp-dataplane-max-legs-per-lane`，但全文仍未定义 reload 语义：哪些参数在线生效（需 drain/quiesce/迁移 leg）、哪些必须重启、修改 threads/mode/max-legs 时在途呼叫/录音 tap 处理、失败回滚与日志；运维热改仍可能中断呼叫或静默不生效。 |
| F12 过载/背压/队列满/pool 耗尽 | **已关闭（设计层）** | §3.2:79-80 packet pool 固定大小、耗尽丢弃计数不阻塞；§3.3:95-98 quiesce 超时/强制丢弃不卡 teardown；§5.4:167-178 邮箱/事件队列有界、溢出策略明确（RTCP 溢出计数+错误/降级，不静默丢 SR/RR/BYE；关键命令不丢）；§6:179-192 每 lane 最大 leg/池配额/队列上限、公平性轮转限包；§8 录音有界队列非阻塞；§10 含 queue full/pool 耗尽/EAGAIN/ENOBUFS 注入。残余：具体容量/水位数值需在实现冻结，录音队列满的告警/验收阈值需明确；不作为阻塞项。 |
| F13 控制面超时/错误恢复/lane 故障监督 | **部分关闭** | §3.3:95-101 与 §5.4:167-178 已补 quiesce 超时/强制丢弃、ack 超时/取消/错误码、邮箱满失败/降级、不丢关键命令、generation 拒绝旧 ack、禁止互等锁；§4 所有权/回滚；§10 含目标 lane 故障/错误注入。仍缺运行时 **lane 线程崩溃/卡死监督与自愈**：心跳/last_progress、lane 退出时其 leg 的批量失效/回退/挂机策略、无响应判定阈值、单次告警；socket 永久/瞬时错误分类与重连/恢复策略也只覆盖 send EAGAIN/ENOBUFS 计数。 |
| F14 统计 reset/可观测性/日志限速 | **部分关闭** | §5.3:148-166 增加 seqlock/双缓冲一致快照、RTCP 统计来源、last_activity/超时/挂机原因、CDR/MOS 从快照读取；§5.4 事件队列溢出可观测；§3.2:76-77 send 错误限速日志。仍缺：统计 reset/epoch 语义（基准窗口如何对齐、回绕/迁移/回退时计数归属）、可导出的最小指标 schema 与 API/CLI/event_socket 命令、控制面错误/回退/超时/队列深度的限速日志与告警策略（仅 send 错误有“限速日志”）；基准未要求先 reset 再统一取快照。 |
| F15 一键复现脚本/JSON/失败证据 | **部分关闭** | §9.1:229-235 明确仓库内 `tools/media-plane-bench/` 一命令构建/运行、输出 JSON schema、commit/host/loadavg/编译参数/原始 CSV、失败证据、退出码、动态端口、一键脚本，方向正确。仍缺可审阅的具体契约：JSON 必填字段/schema 版本、无效 run 判定字段（sender actual_pps 阈值/errors/loadavg/丢包）、基线结果 hash 入库与验收脚本自动判定/非零退出、失败证据具体内容（日志/perf/sched/pcap/加栈）、矩阵分档脚本入口与运行预算；目前只是要求“输出”，尚不能证明一键可复现。 |
| F16 macOS/Linux 平台策略 | **已关闭（策略层；采集细节归 F6）** | §9.3:250-260 增加平台校准门禁：Phase 0 分别在 macOS 与 Linux 测真实 legacy 基线与最小系统调用下界，若与 10x 冲突须交 Owner 依据实测决策平台/阈值，不得静默降标，且三基线如实报告；解决了原“验收平台未定/跨 OS 混用”的策略问题。残余的 macOS ctx/syscall 采集能力与 Linux perf/绑核/governor 细节仍属 F6，需在 Phase 0 落地。 |

### 第二轮结论

**Verdict：ACCEPT WITH CHANGES（仍保留，但范围明显收窄）**

v2 已关闭第一轮的 record 阶段矛盾（F8 子项）、设计层过载/背压/队列满（F12）
与平台策略门禁（F16），并在路径证明、计数术语、oracle 替代丢包判据、故障注入
方面有实质改进。尚未达到首期编码/验收门禁的阻塞项集中在：

1. **F1/F2/F15（基准可执行契约）**：需冻结真实呼叫拓扑与路径证明断言点/计数器、
   链接与二进制身份校验、三基线具体配置/同构建约束、JSON schema/有效 run 规则/
   失败证据与验收脚本退出码；否则“production-faithful、一键复现”仍不可独立验证。
2. **F4/F5/F6/F7（口径与平台采集）**：补齐 packet 分母方向、10ms 包长、warmup
   精确窗口与内部 epoch 对齐、idle 必须定义为“保持建立/桥接但静默”、macOS ctx
   不可用/替代采集、syscall 计数工具与开销、p99 测量点/聚合、RSS 口径与丢包分层归因。
3. **F8/F9（统计验收与运行预算）**：给定量信区间/噪声阈值/交错顺序/有效 run
   剔除和“失败即停”层级；澄清 `cpu_us_per_pkt` 与 `cores_per_leg` 判据重叠；
   冻结 churn 参数、矩阵运行时间/资源预算与 5000 路是否降为 2000 calls 压力档的
   Owner 决策；record 阶段 3 目标需定义基线口径。
4. **F11/F13/F14（运维鲁棒性）**：补配置 reload 语义（未关闭）、lane 线程存活
   监督/崩溃失效与错误恢复分类、统计 reset/epoch 与最小可观测 API/日志限速策略。
5. **F10**：将 §1 的“必然慢于”根因断言改为待 Phase 0 验证的假设，彻底隔离
   standalone 诊断数据。

满足以上项（尤其是 F1/F2/F4/F5/F8/F11/F13/F15）后，可进入阶段 1 编码；当前
v2 仍不能直接作为不可修改的硬验收协议执行。

## 第三轮聚焦复审（v3）

复核对象：`docs/review/media-dataplane/redesign-v3.md`（197 行）、
`docs/review/media-dataplane/stage0-report.md`（185 行）及 `stage0-data/`、
`tools/media-plane-bench/{fs_stage0.c,net_floor.c,build_stage0.sh,run_stage0.sh,conf/}`。
范围：基准/鲁棒性聚焦复审；只读。

### 1. F1..F16 状态（v3 / Stage0）

| Finding | 状态 | v3 / Stage0 证据与残余 |
|---|---|---|
| F1 production-faithful harness / 路径证明 | **部分关闭** | Stage0 已实现真实 `libfreeswitch.la` 链接、真实 session/core_media/bridge/switch_rtp/UDP peer（`fs_stage0.c`、`stage0-report.md:37-71`），并有具体 `path_proof` 字段（sessions/rtp_ready/pump_legs/bridge/timer 标志/legs_forwarded/peer_rx_bad/rtp_stats）。残余：仅覆盖 legacy 路径，`new-dataplane` FAST_RELAY 路径证明尚待阶段 1；JSON/env 未记录 CFLAGS、二进制/库 checksum、链接库路径；未在运行脚本中强制 `oracle.ok`/路径断言失败即非零（`fs_stage0` 退出码只看 `path_ok`，`run_stage0.sh` 不解析 JSON）。 |
| F2 三基线定义/公平性 | **部分关闭** | `tools/media-plane-bench/conf/freeswitch.xml` 固定了 loglevel/pump=0/max-sessions 等，Stage0 实测 ticking/notick/proxy 三基线并写 JSON。残余：500 calls 只有单次运行（100 calls 3 次），无每 run loadavg/CPU 频率/线程绑核；更重要的是**首期只支持 `CF_PROXY_MEDIA`，但 Stage0 §4 推荐用 `normal ticking` 作主验收基线**，见 G1（语义基线错配）。 |
| F3 发送端隔离/loopback | **部分关闭** | peer 为独立子进程，CPU 不计入 FS（`stage0-report.md:54-57`）；JSON 有 `tx_pps_actual/rx_pps_actual`、`peer_tx_errors/peer_rx_bad`，报告称 100/500 calls 偏差 <1%。残余：JSON 未记录 sender CPU、socket buffer、系统 UDP 丢包；`run_stage0.sh` 不校验 pps 偏差并丢弃无效 run；floor 发送端是无节流爆发且 6 次中 relay 仅收 ~80% 包（见 G3）；loopback 生产外推边界仍只在 Stage0 已知边界笼统说明。 |
| F4 计数/方向/腿-呼叫/包类型 | **基本关闭（部分残余）** | Stage0 明确 500 calls/1000 legs、每 leg 50pps、20ms PCMU，并同时给 `cpu_us/rx-pkt` 与 `processed-pkt`（rx+tx）；v3 §2 固定 payload 长度 `8000/pps`、v3 §1/§4 覆盖独立 RTCP/排除 DTMF/CN。残余：10ms ptime 包长/压力档未定义未测；RTCP/DTMF/empty 计数规则未进 Stage0 JSON；`N 路核数` 中“路/call/leg”仍偶有混用。 |
| F5 窗口/启动-teardown/idle | **部分关闭** | Stage0 有 warmup 1s、measure 2/3s、idle 1s，idle 为停止 peer 发送但保持接收/会话（`stage0-report.md:56-57`），并明确 teardown 在测量窗口外（`fs_stage0.c` `_exit`，注释 946-950 行）。残余：与 v2 冻结的 4s load + 10s idle 不一致，1s idle 对 ticking 空载测量过短且未说明变更理由/冻结最终窗口；内部计数器 reset/epoch 与 CPU 快照是否同一零点未在 JSON/文档体现；teardown 通过 `_exit` 完全跳过，挂机/Cleanup 成本未作为单列成本记录。 |
| F6 CPU/ctx/syscall/RSS/p99 平台指标 | **部分关闭（缺口仍大）** | Stage0 JSON 有 cpu/cores/core%/idle/ctx_invol；v3 §4/§5 定义统计快照/epoch。残余：**Stage0 完全未测 syscall/pkt、RSS/leg、p50/p99/p999**；Darwin live 进程 `getrusage` 的 ctx 计数仍不完整（此前 `affinity.md:259-265` 已证明需 join 线程，Stage0 没有 join，JSON `ctx_vol=0`/`ctx_invol` 不能当生产 ctx 口径）；无平台采集工具/命令（perf/dtrace/eBPF）与开销说明。 |
| F7 p99 延迟与丢包/乱序/重复 | **部分关闭** | v3 §10/Stage0 §5 有基础 oracle（bad_version/pt/len、seq_gaps、ssrc、payload；`ts_jumps` 单列），并把 `ts_jumps` 在 normal ticking 的 16–181 差异诚实披露。残余：**无 p99 延迟测量**；JSON 无接收端 UDP/kernel 丢包计数；floor relay 20% 丢包未记录（G3）；oracle `ok` 忽略 `ts_jumps`，需按 mode 冻结 legacy 基准；新数据面"主目标无丢包"仍无有效窗口/阈值定义。 |
| F8 统计验收/record 矛盾 | **部分关闭（record 已关闭）** | record 阶段 3 单列已一致；v3 §7/Stage0 §4 给出 10x 校准表并诚实指出 notick/proxy 在 macOS 1000 legs 低于 floor、10x 不可达，建议 Owner 决策，避免伪造。残余：500 calls 仅单次、无 CI/IQR/统计显著性，env loadavg 17.5 未作有效性门槛；无交错轮换；`cpu_us_per_pkt`/`cores_per_leg` 判据仍重复；**验收基线由 `proxy_media` 被换成 `normal ticking` 的公平性问题（G1）**；1000 calls→500 calls 降格未解释（G4）。 |
| F9 矩阵/场景/运行预算 | **部分关闭** | 5000 legs 明确因 macOS `maxprocperuid=2666` 无法实测、外推值显式标注（`stage0-report.md:32-35`）；Stage0 已跑 100/500 calls 三基线 + floor；v3 §7 规定阶段 1 同 harness/JSON 复测。残余：矩阵只剩 100/500 calls，原主验收 1000 calls（2000 legs）消失；10ms/churn/RTCP/negative eligibility/RTCP 等未跑；无运行时间/资源预算数值；5000 legs 定义、10 核上限与 5000 路/call 换算需明确（G4）。 |
| F10 旧 standalone 根因断言 | **部分关闭** | Stage0 用真实基线取代旧 12.8/19–20 数字，报告诚实说明真实旧路径 55–75 µs；但 v3 §1:8-11 仍保留“必然慢于旧 poll/recv 线程模型”的未证断言（尚无 new-dataplane 实测）。应改为待阶段 1 验证的假设。 |
| F11 配置热更新 | **部分关闭** | v3 §5:146-149 新增“配置 reload 只影响新 call（已有 FAST_RELAY 保持到 quiesce 或运维显式 drain），统计 reset 使用 epoch 并清空快照”，语义从无到有。残余：线程数/mode/max-legs 修改时新 call 是否换 lane、旧 lane 何时销毁、非法值校验/回滚、运维显式 drain 接口/命令未定义。 |
| F12 过载/背压/队列满/pool | **已关闭（设计层）** | v3 §3/§4/§5 固定池耗尽丢弃计数、quiesce 超时强制停止计 `quiesce_drops`、邮箱/事件队列有界与关键命令可靠队列、RTCP 溢出触发降级、日志限速；阶段 1 需冻结具体容量/水位。 |
| F13 控制面/故障监督/恢复 | **部分关闭** | v3 §5:146-149 新增每 lane heartbeat/epoch、协调器检测无响应/错误超限→标记 pair 故障并安全 hangup/fallback，补上了第二轮缺的监督契约；§5:122-126 明确 quiesce 50ms（10–200ms）超时强制。残余：heartbeat 阈值/检测周期、协调器 A 自身故障场景、lane 崩溃时 B 侧状态机与测试未具体化；错误分类（瞬时/永久）与恢复策略有限。 |
| F14 统计 reset/可观测性/日志 | **部分关闭** | v3 §4 给出统计快照 schema/seqlock/epoch；§5 reset epoch 清空快照、日志限速。残余：无运行时导出 API/event_socket/CLI 指标 schema 与告警；Stage0 JSON/benchmark schema 未含 syscall/RSS/p99/队列深度/丢包分层字段；日志限速仅局部提及，无 token-bucket/状态迁移规则。 |
| F15 一键复现/JSON/失败证据 | **部分关闭** | 已提交 `build_stage0.sh`/`run_stage0.sh`/`conf/`/JSON/env + 原始数据，命令与单点示例完整；JSON 字段可读。残余：无 JSON schema 版本/必填字段契约、无基线 hash 入库、无 CFLAGS/二进制 checksum、无 per-run loadavg/CPU 拓扑；`run_stage0.sh` 不检查 JSON（oracle/path_proof/pps/loadavg 全不校验）、不保留失败证据、覆盖 data 目录；无失败退出语义与 Linux 入口。 |
| F16 平台策略 | **已关闭（策略层；Linux 待测）** | v3 §7/Stage0 §4 明确 macOS 下界与不可达结论、Linux 必须同 harness/net_floor 重测、不得宣称 Linux 数据；平台校准/不静默降标策略到位。残余：Linux 基线/threshold 尚未产生，阶段 1 启动前仍需 Owner 冻结；属预期待办。 |

### 2. Stage0 路径证明、计数窗口、平台下界与 10x 校准表的诚实性/自洽性检查

**总体：诚实度明显提升，数学自洽，但存在两处会直接扭曲阶段 1 验收的实质问题。**

- **自洽性核对通过**：500 calls 下 ticking 74.80/10=7.48 µs、notick 57.46/10=5.75 µs、
  proxy 55.29/10=5.53 µs；对 6.45 µs floor 的理论上界 11.6×/8.9×/8.6× 计算正确；
  100 calls 目标 8.66/7.31/7.34 µs 也正确。报告明确承认 notick/proxy 在 macOS 1000 legs
  10x 低于物理下界、拒绝伪造不可达数字、5000 legs 未实测只给外推，属于诚实披露。
- **路径证明**具体且可抽查：`path_proof` 的字段与 12 份 JSON 一致，`pump_legs=0`，
  normal ticking 的 `timer_legs=200/1000`、notick 的 `notimer_flag_legs`、proxy 的
  `proxy_flag_legs` 均匹配；oracle `ts_jumps` 在 normal ticking 有 34/181 次并主动披露，
  没有隐藏。已知边界（无 SIP/sofia、只测 PCMU 20ms、无 RTCP/record/DTLS/SRTP/ICE）
  也写得清楚。
- **但存在 G1（基线错配）与 G2/G3（数据有效性与 floor 方法）如下。**

### 3. 新一轮发现（残余阻塞/主要项）

#### G1 [严重·阻塞] 首期只支持 `CF_PROXY_MEDIA`，验收却建议对 `normal ticking` 取 10x：同语义基线错配

**证据**：`redesign-v3.md:9-13` 明确首期 fast relay 只覆盖 `CF_PROXY_MEDIA` 同 codec
relay，普通 non-proxy bridge 固定 legacy、不进入首期 FAST_RELAY；但
`stage0-report.md:29-31,132-139` 与 `redesign-v3.md:177-182` 却建议主验收以
`normal ticking`（真实 FS 普通 bridge + 解码/重编码/定时器，74.8 µs）为基线，
而把其语义对应的 `proxy_media` legacy（55.3 µs）只作为“严格对照/物理上界”，
并承认对 proxy 10x 不可达（目标 5.53 < floor 6.45）。
`calls500-proxy-ticking.json` 显示 proxy 模式 `timer_legs=0`、`ts_jumps=0`，与
normal ticking 的 `timer_legs=1000`、`ts_jumps=181` 也不是同一路径。
  
**影响**：阶段 1 新数据面只替换 proxy_media 的每包路径，却用包含普通 bridge
decode/re-encode 与每会话 tick 成本的 `normal ticking` 做 10x 分母，等于用更难但
不同的基线换取“可达”的 7.48 µs 目标；即使阶段 1 达到 10x vs ticking，它对实际被替换
的 proxy_media legacy 可能只有 ~8.6x 甚至更低，且没有证明普通 bridge 场景受益。
这违反“同输入/同功能路径对比”的公平性，可能让阶段 1 以错误基线通过。

**建议**：阶段 1 硬验收基线必须是同语义的 **`CF_PROXY_MEDIA` legacy（proxy_media）**
（以及如实报告 normal ticking/notick 供产品决策），并明确 macOS 上对 proxy 的相对
上限约为 55.3/6.45≈8.6x、10x 需 Linux/更低 floor 或 Owner 改写目标；若 Owner 坚持
对 normal ticking 10x，应把它明确为阶段 2（普通 bridge 可进入 FAST_RELAY 后）的
产品目标，不能作为阶段 1 proxy-only 实现的通过判据。同时冻结 normal ticking 的
`ts_jumps` 为 legacy 语义基线，避免 proxy oracle 与 normal oracle 混用。

#### G2 [严重·阻塞] Stage0 统计有效性不足：500-call 单次、loadavg 17.5 未纳入有效性、无 CI

**证据**：`stage0-data/env.txt` 记录 `loadavg: 17.50 12.80 6.83`（10 核笔记本）；
`stage0-data/` 中 500 calls 每个基线只有 1 个 JSON（100 calls 3 次）；报告
`stage0-report.md:82-83` 仅说 loadavg 波动、500-call 单次、<10% 当噪声；运行脚本
不记录每 run loadavg/CPU 频率/线程放置，也不因 loadavg 或 pps 偏差拒绝 run；
无 CI/IQR/统计检验。10x 校准与“建议冻结阈值”均建立在 500-call 单次测量上。

**影响**：在 17.5 loadavg 的共享笔记本上，单次 500-call 基线不能支撑硬验收阈值；
P/E 核放置/频率/后台抢占可显著改变 UTC/STIME 比值与 core%/leg（此前
`affinity.md:224-233` 同配置范围 12.35–28.67 µs/pkt）；用该单次值冻结 7.48 µs 目标
没有统计置信度，也可能使阶段 1 的通过/失败判定不可复现。

**建议**：主校准点（至少目标基线 proxy_media 与 normal ticking/notick）在受控条件
下重复 ≥5–9 次并交错轮换，输出 median/IQR/min-max/95% CI；记录每 run loadavg、
host/CPU 拓扑、频率/thermal、实际 pps/errors/drop；定义可复现的有效 run 门槛
（如 loadavg 阈值、offered pps 偏差、零非法丢包、路径证明/oracle 通过），无效 run
剔除并记录；阈值冻结取 CI 下界或明确保守规则，不能取单次最优/最低值。Linux
按 F16 计划重测后再冻结跨平台阈值。

#### G3 [主要] `net_floor` 下界方法过于乐观且隐藏 20% 丢包：6.45 µs 不能直接代表 1000-leg event-loop 下界

**证据**：`tools/media-plane-bench/net_floor.c` 为单 socket 紧循环；sender 子进程
无节流连续 `sendto` 100,000 包（87-90 行），`floor.jsonl` 中 relay 模式
`recv=80351/79654/80381`，即约 **20% 包未到达**，但报告 §3.3 只给
`recv+sendto median 6.45 µs`（[6.37–6.50]），未披露丢包/接收端缺失；也没有
poll/kqueue/epoll 对 1000 个 fd、50pps/leg 分散到达的 poll/event 分发成本。
报告称其为“lane 直转最小模型/平台下界”，并据此算出相对 ticking 上界 11.6×
（74.8/6.45）、notick/proxy 8.9×/8.6×。

**影响**：单 socket 满速紧循环缺少事件循环轮询、每 fd 状态更新、真实 50pps 分散
到达的唤醒/批处理成本，可能低估实际可达的最小每包 CPU（真实 lane 1000 legs 下界
应高于 6.45 µs）；若如此，阶段 1 的“紧但可达 11.6×”可能进一步收紧甚至不可达。
同时发送端 20% 丢包说明该 floor 运行本身不是有效、“无丢包”的样本，却未作为
无效 run 处理，削弱数据可信度。

**建议**：补充并报告多 fd、有节奏的 event-loop floor（例如 1000 fds 按 50pps/腿
到达，epoll/kqueue poll + recvmsg/sendto），记录实际 sent/recv/丢包/ctx/syscall，
与 `net_floor` 当前 tight-loop 结果并列；明确区分“单 socket 吞吐下限”和“1000-leg
事件循环实际下界”；重算 10x 理论上界并披露 floor 丢包率；若 tight-loop floor 保留，
必须标注其乐观性质，不可作为“物理不可达”的唯一依据。

#### G4 [主要] 验收规模从 1000 calls 降为 500 calls 未解释；5000 legs 解释与术语需补全

**证据**：v2 §9.2 主验收为 1000 calls（2000 legs）；v3 §7 / Stage0 §4 主验收
改为 500 calls（1000 legs），未说明原因或 Owner 决策。Stage0 §1.5 说 5000 legs
因 `maxprocperuid=2666` 无法实测，给出线性外推 18.7/14.4/13.8 cores 与 10x 目标
1.4–1.9 cores；但测试机只有 10 核，18.7 cores 本身不可在同一主机线性运行，
且未说明 5000 legs 对应 2500 calls/5000 session threads（vs 5000 calls=10000
legs/10000 sessions），也未说明为何 1000 calls（2000 sessions，理论上 <2666）
也未测。

**影响**：验收规模下调可能被误认为“通过”，且 5000 legs 外推在 10 核机上
隐含不可行；对 Owner/评审的规模承诺与资源需求（session 线程、FD/端口、内存、
CPU 核数）不清。

**建议**：显式记录从 1000 calls 降到 500 calls 是否因资源/时间约束、需 Owner 确认；
补充说明为何未测 1000 calls（若是 `ulimit -u` 或 fd/内存，应给具体数字与限制）；
在文档中统一 `calls/legs/sessions/threads` 换算并明确 5000 legs 的定义；说明
10 核主机无法承载 18.7 cores ticking 外推、5000 legs 只能在更大 Linux 机实测，
且新数据面 1.4–1.9 cores 目标同样需 Linux 验证；给 Linux 矩阵的预计资源/时间预算。

#### G5 [主要] Stage0 未覆盖 v2/v3 要求的 syscall/RSS/p99/RTCP 与有效运行字段

**证据**：Stage0 JSON 只有 CPU/cores/idle/ctx/packet/path_proof/oracle 基础字段；
没有 syscall/pkt、RSS/leg、p50/p99/p999、接收端丢包/队列、sender CPU、per-lane/
session CPU 拆分；报告 §2 已知边界承认未测 RTCP/DTLS/SRTP/ICE，但 v3 §1 已把
**独立 RTCP socket + lane poll/tx_ctl** 纳入阶段 1 范围，Stage0 没有 RTCP 基线
或 oracle 数据。v3 §7 仅说阶段 1 用“同一 JSON 字段”复测，会继承这些缺口。

**影响**：阶段 1 的硬验收表（v2/v3 所列指标）缺少 Stage0 基线数值，后续无法判定
是否退步；RTCP 是阶段 1 新职责但未做基线记录，性能/语义 oracle 均无对照。

**建议**：在阶段 1 启动前扩展 harness JSON/schema：syscall 计数（Linux perf/eBPF，
macOS 声明不可测或 dtrace 方案）、RSS 峰值/稳态/每 leg（统一字节单位）、p50/p99
延迟测量点与聚合、丢包分层计数、sender CPU/实际 pps/errors、per-lane/session CPU
拆解、cfg/CFLAGS/commit/binary hash/loadavg 元数据；并补 RTCP-on/off 小规模
基线（SR/RR/BYE/事件队列）与 oracle 对照；若首期 RTCP 纳入 fast path，需明确
RTCP 开销计入 `cpu_us_per_pkt` 分子/分母的规则。

#### G6 [主要] 运行脚本缺少有效 run 判定、失败即停与失败证据；oracle 退出条件偏松

**证据**：`tools/media-plane-bench/run_stage0.sh` 仅 `set -eu` 与固定循环，
不解析生成 JSON、不校验 `path_proof.ok`/`oracle.ok`/pps 偏差/loadavg/丢包，
直接覆盖 `stage0-data/`；`fs_stage0.c` 末尾 `_exit(path_ok ? 0 : 1)` 只按
`path_ok` 退出，`oracle.ok` 未进入退出码，`ts_jumps` 被排除在 oracle.ok 外；
env.txt 仅开始前记录一次 loadavg，无 CFLAGS/二进制 checksum/每 run 主机状态；
无失败时保留日志/pcap/perf/sched 证据的机制。`net_floor` 的 20% 丢包也不会
导致脚本失败。

**影响**：无效 run（路径未证明、oracle 失败、pps 不达标、高负载/丢包）会静默
写入数据目录并可能被当作基线；失败无法审计，一键复现实际上只“跑命令”不保证
“有效并判失败”。

**建议**：增加 JSON schema/必填字段与退出码契约：`path_proof.ok`、`oracle.ok`
（分 mode 定义 `ts_jumps` 容差）、offered pps 偏差阈值、sender errors=0、
loadavg/空闲阈值、丢包/队列阈值任一失败即非零并保留失败目录与证据；run_stage0
不得覆盖旧数据，带 schema 版本/基线 hash/每 run 元数据/CFLAGS/二进制 checksum；
失败即停规则写入脚本与 README；Stage0 提交的 JSON 也应有有效性标记。

#### G7 [次要] 已知边界与文档内小不一致

- `stage0-report.md` §2 已知边界诚实说明无 SIP/sofia、只测 PCMU 20ms、无
  RTCP/record/DTLS/SRTP/ICE、笔记本噪声；但 §1 结论仍称“已把旧 standalone
  模型替换为 production-faithful harness”，建议措辞限定为“媒体数据面级
  production-faithful（核心入口，不含 SIP/SDP 协商阶段）”，避免被读成端到端。
- v3 §1/Stage0 §4 推荐的 500 calls 50pps 与 v2 的 4s load + 10s idle 不一致：
  Stage0 实际用 2s(500)/3s(100) load + 1s idle；应说明为何缩短、是否足够
  观察 ticking 空载与稳定态，或恢复 4s+10s 并在报告中给出时长/代价。
- “no-tick/normal ticking/proxy_media”中 normal bridge oracle 的 `ts_jumps`
  已诚实记录，但需在 v3 的 oracle 章节明确每 mode 的冻结期望（特别是
  proxy_media 与 stage1 fast relay 对比必须用 proxy oracle，而非 normal bridge）。

### 4. 第三轮结论与残余项

**Verdict：ACCEPT WITH CHANGES（Stage0 结果诚实且 10x 校准数学自洽，但阶段 1 验收契约尚不可冻结）**

Stage0 的改进值得肯定：真实 FS 路径与具体 path_proof、明确 warmup/measure/idle、
真实三基线实测、`cpu_us/rx-pkt` 与 `processed-pkt` 双口径、对 macOS 下界与
notick/proxy 不可达的诚实披露、5000 legs 外推标注、一键脚本与原始 JSON 均已落地；
F12 已关闭，F16 策略门禁已关闭，record 矛盾已关闭，F4/F5/F6/F7/F14/F15 等较第二轮
有明确推进。

阶段 1 启动前仍需处理的残余阻塞/主要项：

1. **G1 基线公平性**：阶段 1 只能替换 `CF_PROXY_MEDIA`，硬验收必须对同语义
   `proxy_media` legacy（55.3 µs）评估并如实报告 normal ticking/notick 对照；
   若要求对 normal ticking 10x，应作为阶段 2 普通 bridge 目标或 Owner 明确
   改目标/平台，不得用不同语义基线让阶段 1 proxy-only 通过。
2. **G2 统计有效性**：500-call 单次 + loadavg 17.5 不能冻结阈值；需 500-call
   重复 ≥5–9 次、交错顺序、CI/IQR、每 run loadavg/CPU 状态与有效 run 阈值。
3. **G3 平台下界**：修正/重测 net_floor（披露 relay 20% 丢包；补 1000-fd 50pps/
   腿 poll+recv+sendto 的 event-loop floor），重算 10x 理论上界。
4. **G4 规模口径**：解释 1000 calls→500 calls 降格及 5000 legs 线程/呼叫/
   核数/10 核上限/外推不可行性，Owner 确认最终主验收规模。
5. **G5/G6 指标与复现门禁**：补齐 syscall/RSS/p99/RTCP/丢包/sender 指标与
   RTCP-on 基线；run_stage0/JSON 增加 schema/有效 run/失败即停/失败证据/二进制
   与 CFLAGS/每 run host 元数据；`oracle.ok` 与退出码纳入真实校验。
6. **v3 文本残余**：F10 §1 的“必然慢于”改为待验证假设；F11 热更新的线程/mode/
   回滚/drain 语义；F13 心跳阈值与协调器自身故障；F14 运行时观测导出 API；
   F6 的 macOS ctx 不可用说明；统一 10ms 包长/最终 load+idle 窗口。

完成 1–5 后再进入阶段 1 编码/QA；在此之前 Stage0 可作为诊断基线，不应作为
不可修改的最终硬验收阈值。

---

## 第三轮聚焦复审（v3）

复核对象：`redesign-v3.md`、`stage0-report.md`、`stage0-data/`、`tools/media-plane-bench/`
（只读审查，未重新运行基准，未修改设计/源码）。聚焦基准口径、harness 可信度、
路径证明/oracle 骨架、环境与复现、Stage0 10x 校准自洽性；I/O 细节结论同时见
`review-io-performance.md` 第三轮章节。

### 1. F1..F16 逐条状态（v3 + Stage0 后）

| Finding | 状态 | 第三轮证据与残余 |
|---|---|---|
| F1 production-faithful harness / 路径证明 | **部分关闭（实质进展）** | 已有 `tools/media-plane-bench/{fs_stage0.c,net_floor.c,build_stage0.sh,run_stage0.sh,conf/}`：真实链接 `libfreeswitch.la`、真实 `switch_core_session_t`/core media/`switch_rtp`/`switch_ivr_multi_threaded_bridge`/UDP peer 子进程；JSON 有 `path_proof`（sessions/rtp_ready/pump/proxy/timer/notimer/bridges/legs_forwarded/stats）。残余：未经过 SIP/sofia（报告诚实声明，SIP/信令在测量窗口外可接受，但真实呼叫拓扑需阶段 1 smoke）；路径证明未校验 `libfreeswitch`/二进制 hash/commit 之外的构建身份（`env.txt` 仅 git/cc/uname/loadavg）；oracle 字段仅常量 payload，未做 legacy vs new 差分；`oracle` 未进入退出码（见 B-5）。 |
| F2 三基线定义/公平性/隔离 | **部分关闭** | 已实现 normal ticking / normal notick / proxy（`proxy` 实际 `timer_legs=0`，与 ticking 无关）；同一 run 隔离，env 记录 build/commit，path_proof 验证 flags；但 `run_stage0.sh` 配置表未在报告中冻结为“精确参数表”，`proxy ticking` 名称易误解，500-call 仅单次、loadavg 17.50 高噪声，无二进制/编译 flags hash、无交错轮换。 |
| F3 发送端隔离与干扰/loopback | **部分关闭** | `fs_stage0.c` peer 为独立 fork 子进程，CPU 不计入 FS `getrusage(RUSAGE_SELF)`；JSON 有 `tx_pps_actual`/`rx_pps_actual`、`peer_tx_errors`，100/500 calls 实际 pps 接近目标。残余：peer 用单进程 `poll` 1000 fd + 1ms tick 发送，无 sender CPU/发送预算/多进程分片；未记录 OS UDP drop/SO_RCVBUF 实际值；loopback 无 NIC/softirq 外推边界未写入；`net_floor` sender **无节流无错误检查**且 relay 丢约 20%（B-1）。 |
| F4 计数/方向/包类型/腿-呼叫定义 | **部分关闭** | stage0-report/JSON 明确 `calls=500, legs=1000, pps_per_leg=50`，`rx_packets/tx_packets` 为 peer 侧收/发，`cpu_us_per_processed_pkt` 明确除 `dtx+drx`；但 `cpu_us_per_rx_pkt` 实际分母 `drx` 是 **peer 收到 FS 转发的包**（`fs_stage0.c:852-854`），不是 FS 侧入向 RX；报告文字“peer 收到/转发对应的 RX RTP 包数”含糊；丢包/发送失败时分子分母口径会分离（B-4）。10ms ptime 包长未在报告冻结（代码 `payload_len=8000/pps` 变 80B，仍未报告）。 |
| F5 测量窗口/启动-teardown/idle | **部分关闭** | 有 warmup 1s、measure 2/3s、idle 1s；idle 用 `stop_tx=1` 保持 1000/2000 sessions + bridge 存活静默，语义比 v2 之前清晰；teardown 在测量窗口外且进程 `_exit`。残余：500-call 单次、时长 2s+1s idle 远短于 v2 的 4s+10s/≥5 reps；JSON 无每 run loadavg/epoch/计数起点对齐；idle 1s 样本很短（ticking idle cores 4.50 > load 3.73，报告自注单次噪声）。 |
| F6 CPU/ctx/syscall/RSS/p99 平台采集 | **部分关闭** | 已用 `getrusage(RUSAGE_SELF)` 采集全进程 CPU 并排除 peer，输出 `ctx_vol/ctx_invol`（macOS vol=0 已知）；env 记录 host/cpu/cores/ulimit/cc/loadavg。残余：无 syscall/pkt 采集（无 recvmsg/recvmmsg/sendmsg/epoll_wait/kevent 分类）；无 RSS/leg；无 p99/p50/p999 延迟；无 per-run loadavg、CPU 频率/P-E 核/thermal、编译 flags/二进制校验；未给平台采集命令/工具；Stage0 报告未说明 macOS ctx 不可用的替代口径。 |
| F7 p99 延迟与丢包/乱序/重复 | **部分关闭** | oracle 输出 `bad_version/bad_pt/bad_len/seq_gaps/ts_jumps/ssrc_changes/payload_mismatch/rx_packets`；`peer_rx_min/max`、`peer_rx_bad` 可辅助丢包；500-call 基线 seq_gaps=0。残余：**完全没有 p50/p99/p999 延迟字段**；没有乱序/重复独立计数、没有 kernel UDP drop 分层；oracle 是自洽常量 payload 检查而非 legacy vs new 差分；`seq_gaps` 不在 oracle.ok/退出码；ticking ts_jumps 16–181 未冻结容许规则。 |
| F8 统计验收/判据/record 矛盾 | **部分关闭** | Stage0 report §4 给出明确 10x 校准：macOS 主验收 normal ticking，notimer/proxy 因低于 6.45µs floor 明确标注不可达，Linux 待重测，不静默降标；record 阶段 3 保持独立。残余：阈值基于单次 500-call、loadavg 17.5、有缺陷 floor（B-1/B-2）；主验收从 1000 calls/2000 legs 降为 500 calls/1000 legs 未记录 Owner 决策（B-3）；无置信区间/有效 run/噪声剔除/交错规则；v3 未写出最终 Owner 已确认阈值。 |
| F9 矩阵/场景/运行预算 | **部分关闭** | 已有 100 calls×3、500 calls×1、三基线、floor；有明确 run 命令/脚本。残余：无 1000 calls/2000 legs、无 5000 legs（仅外推）、无 10ms ptime 压力、无 churn 参数/速率、无过载/丢包场景、无 relay+record 数据；`MAX_CALLS=800` 限制 harness；运行预算/超时/资源上限未文档化；500-call 只 2s+1s 且单次，统计功效不足。 |
| F10 旧 standalone 数字与根因结论 | **已关闭** | v3 删除旧“必然慢于旧 poll/recv 模型”的根因断言；Stage0 report 用真实 FS 基线（74.8/57.5/55.3 µs）替代 12.8/19–20 µs 旧 standalone（仅诊断），并明确 old standalone 不作验收基线；v3 §1 以经校准的目标表述。 |
| F11 配置热更新 | **部分关闭** | v3 §5 补充“配置 reload 只影响新 call；已有 FAST_RELAY 保持到 quiesce 或运维显式 drain”，解决 reload 中断在途呼叫问题方向；仍缺：各配置项（threads/mode/max-legs/eligibility/事件队列容量）哪些可热改、哪些重启、失败回滚/日志、reload 后既有 leg 的 drop/quiesce 行为与观测。 |
| F12 过载/背压/队列满/pool 耗尽 | **已关闭（设计层）** | v3 §5 明确 quiesce 50ms（10–200ms 可配）超时强制丢弃并计 `quiesce_drops`、仍发布快照并 ack；邮箱关键命令保留配额/可靠 completion；RTCP 高优先级有界队列溢出计数并触发 pair 降级；事件错误/统计可合并丢弃计数；lane 不阻塞。残余具体容量/水位数值待实现冻结，不作为阻塞项。 |
| F13 控制面超时/错误恢复/lane 故障监督 | **部分关闭** | v3 §5 增加 heartbeat/epoch、控制协调器检测 lane 无响应/错误超限 → pair fault + session safe hangup/fallback；quiesce ack 超时强制策略、迟到 ack generation/sequence 拒绝、每 lane 控制邮箱；仍缺：lane 线程崩溃后其 leg 的确定性回收/重注册状态机与无响应阈值/告警单次策略、socket 永久/瞬时错误分类/重连规则（仅 send EAGAIN/ENOBUFS 明确）。 |
| F14 统计 reset/可观测性/日志限速 | **部分关闭** | v3 §4 给出快照 schema 字段（ssrc/seq/ts/count/bytes/last_tx_wall_ns、RR 统计、last_rx/last_tx 纳秒、seqlock 版本）；§5 日志限速/不引用 session 指针、stats reset 用 epoch 清空快照、lane heartbeat/epoch；仍缺：最小可导出观测接口/CLI/event_socket schema、控制面错误/回退/队列深度/超时限速日志与告警完整策略、基准每 run reset/epoch 对齐（目前 getrusage/counter 差值，无 stats reset 证据）。 |
| F15 一键复现脚本/JSON/失败证据 | **部分关闭（实质落地）** | 已有 `build_stage0.sh`/`run_stage0.sh` 一键构建运行、`stage0-data/` JSON+env+floor、脚本输出 JSON；`fs_stage0` 返回 path_ok 非零退出。残余：无 JSON schema 版本/必填字段校验/汇总解析器/验收判定脚本；无二进制/编译 flags/动态库 hash；无失败运行保留证据（日志/perf/sched/pcap/堆栈）；`run_stage0.sh` 覆盖数据目录、固定 floor 端口 45601–45603（TOCTOU），无 per-run loadavg/失败原因/退出码规范；`oracle.ok` 不触发非零退出（B-5）。 |
| F16 macOS/Linux 平台策略 | **已关闭（策略层）** | v3 §7/stage0-report §4 明确 macOS 用本机数据校准、Linux 必须用同 harness+floor 重测后冻结阈值，禁止宣称 Linux 数据；三基线如实报告；macOS affinity/ctx 限制已知。残余 Linux 数据尚未产出，属阶段 1 前执行项，不是策略缺口。 |

### 2. 第三轮新发现（基准与校准）

#### B-1 [Major] `net_floor` 作为“物理下界”的方法学不成立：单 socket 无节流 blast、约 20% 丢包、无事件循环/头改写

- **证据**
  - `stage0-data/floor.jsonl`：relay `sent_target=100000`，`recv=80351/79654/80381`（丢失约 19.6–20.4%）；`cpu_us_pkt=6.39/6.44/6.38` 按 `recv` 计算。
  - `tools/media-plane-bench/net_floor.c:83-125`：一个 UDP socket；child sender `for (i<n) sendto(...)` 无 pacing/无错误检查；receiver 阻塞 `recv()` 紧循环，relay 用另一个 unbound `out_fd` `sendto`（不含 `sock_input==sock_output` 别名、不含 kqueue/epoll、不含多 fd poll、不含 RTP header parse/rewrite）；`SO_RCVTIMEO=200ms` 仅用于退出。
  - `stage0-report.md` §1/§4 将 6.45 µs 等同“lane 直转最小模型/物理下界”，并算 ticking 最大理论上界 74.8/6.45=11.6×，据此称 ticking 10x“紧但理论可达”；但真实新 lane 必含 poll/event loop（affinity.md 测得 K=1 ~9.5–11.4 µs/poll、events/poll 3.4，约 3 µs/pkt 摊销）、1000 fd 事件分发、RTP 解析/头改写、控制/快照开销，floor 未含这些；单 socket floor 也不代表 1000 legs/50pps 多 fd 场景。
- **影响**
  - 可能把 ticking 10x 也误判为可达（实际 floor + poll/改写可能 >7.48 µs），Owner 据此锁定的阈值不可达；或 floor 因过载丢包测得偏高/偏低且不可复现；阶段 1 实现会在错误基线上进退两难。
- **修复建议**
  - 新增 production-like **lane floor**：1000 UDP sockets、每腿 50pps paced sender、真实 kqueue/epoll 事件循环、每次事件 1 个 recv（与 batch=1 契约一致）、同族 alias fd sendto、最小 12B 头解析/改写、无 FS session/bridge；报告 offered pps、received、drop、syscall/pkt、events/poll、cpu_us/pkt（lossless），macOS/Linux 各测。
  - 保留原 `net_floor` 仅作 raw tight-loop syscall 参考，修改为 paced/lossless、检查 send 错误、使用与 v3 一致的 socket 形态；任何“最大理论上界”只用 production-like lane floor 计算；若 ticking 10x 仍低于 lane floor，明确标注“不可达，需 Owner 决定”。

#### B-2 [Major] Stage0 主校准数据为 high-load 单次运行，缺重复/交错/噪声有效性与区间，阈值 7.48 µs 不稳定

- **证据**
  - `stage0-data/env.txt`：`loadavg: 17.50 12.80 6.83`（10 核 Apple M4）；`run_stage0.sh:29-37`：100 calls 3 reps，500 calls 每基线仅 1 次，`--seconds 2 --warmup 1 --idle 1`；500-call JSON 无 run 时间戳/loadavg/有效性；100-call 3 份仅覆盖 3s，500-call 无重复。
  - `stage0-report.md` §2 自认笔记本 loadavg 波动、500-call 单次、小于 ~10% 噪声不解读；但 §3.2/§4 仍以单次 500-call 74.80/57.46/55.29 冻结 10x 目标 7.48/5.75/5.53；500-call ticking idle cores 4.50 反而高于 load 时 3.73，报告说与单次噪声有关；JSON 的 `ctx_vol=0`，`ctx_invol` 2.9/pkt（ticking）反映高抢占/负载。
- **影响**
  - 单次运行 + 高 loadavg 可能导致基线/floor 偏移（P/E 核迁移、频率/thermal、cache 压力），7.48 µs 阈值误差未量化；阶段 1 验收可能因噪声随机通过/失败，违背 v2 §9“5 次重复、噪声超阈值重跑、median/min-max”的冻结规则。
- **修复建议**
  - 按 v2 §9.1 恢复/执行：受控空闲主机（或 Linux 服务器）、≥5 次重复、基线/新路径交错轮换、每 run 记录时间戳/loadavg/CPU 频率/P-E 核/是否有效；报告 median[min–max]、IQR/置信区间，剔除噪声 run 规则与阈值写入 `run_stage0.sh` JSON 输出；阶段 1 阈值用保守下界（例如基线较低分位对应更严格要求）而非单点；若主机无法空闲，明确标注 Stage0 为“初步方向校准”，阈值不得冻结。

#### B-3 [Major] 验收工作负载从 v2 1000 calls/2000 legs 缩为 500 calls/1000 legs，5000 legs 仅外推且 harness `MAX_CALLS=800`，范围变更未记录 Owner 决策

- **证据**
  - v2 §9.2 主验收：1000 calls（2000 legs，50pps/方向，20ms，4s load+10s idle，≥5 reps）；v3 §7/stage0-report §1/§4 主校准点改为 500 calls/1000 legs，Stage1 复测矩阵写 100/500 calls；`fs_stage0.c:44` `MAX_CALLS 800`（当前 harness 连 1000 calls 也无法配置）；stage0-report 说明 5000 legs 因 `kern.maxprocperuid=2666` 无法在 mac 实测仅线性外推；v3 未提 Owner 对缩小主验收规模的批准。
- **影响**
  - 500 calls/1000 legs 与 1000 calls/2000 legs 的 per-pkt CPU 不可直接外推（单 lane fd 数/批处理/内存工作集/策略切换不同，且 stage0 500-call 已有 `core%/leg` 0.276–0.373%）；用 500-call 数据宣称生产 5000 legs 目标缺少证据；范围静默缩水会影响验收可信度。
- **修复建议**
  - 在 stage0-report/v3 中显式列出“1000 calls→500 calls 主校准、5000 legs→外推”的变更理由、证据（ulimit/maxproc）并要求 Owner 确认；Linux 上跑 1000 calls（2000 legs）和（若资源允许）5000 legs，或把新数据面线程规模降下来后用同一 harness 验证；
  - harness 提高 `MAX_CALLS`/按平台支持 1000+ calls（或拆分多进程），在矩阵表中分平台写明已验证档位与未验证外推档位，禁止把外推写作实测。

#### B-4 [Major] `cpu_us_per_rx_pkt` 分母是 peer 收到转发包而非 FS 入向 RX，且 `processed` 双向分母易误读

- **证据**
  - `fs_stage0.c:852-854, 925-931`：`us_per_rx = cpu_us / drx`，`drx = g_shared->rx_total` 的差值 = peer 子进程收到 FS 转发包数；`us_per_proc = cpu_us / (dtx+drx)`（dtx=peer 发出、drx=peer 收到）；JSON 字段名为 `tx_packets/rx_packets` 但定义在 peer 侧；`stage0-report.md` §3.1 注释写成“FS CPU / peer 收到/转发对应的 RX RTP 包数”未说清是 peer RX 而非 FS RX；500 ticking tx=100228/rx=99994 差约 0.23%（in-flight/边界），未来丢包/失败/降级会显著分离。
- **影响**
  - F4 仍未真正冻结；新路径若丢弃/拒绝包，其 CPU 仍被消耗而分母只计被 peer 收到的成功转发包，per-pkt 会偏高或与 legacy 不同口径；审阅者/实现者可能误用“FS inbound rx”重算导致阈值比较不一致。
- **修复建议**
  - 冻结并文档化计数点：FS socket 成功接收的入向 RTP（rx_fs）、FS 尝试/成功/失败发送（tx_fs_attempt/success/error）、peer 发出、peer 收到转发、各层丢包；JSON 改名 `cpu_us_per_fs_rx_pkt` / `cpu_us_per_peer_forwarded_pkt` / `cpu_us_per_processed_pkt` 并写清公式，基线/new 必须同一分母；失败/过载用例同时报告。
  - `processed` 明确 note 为双向包各计一次（1 个单向 relay 包会同时计 tx+rx 两次），不要与 `cpu_us/rx-pkt` 混用做 10x 判据；验收只用一个预注册主指标。

#### B-5 [Major] Oracle/路径证明门禁未绑定退出码与 run 脚本；oracle 覆盖仅骨架且允许 `ts_jumps` 未冻结

- **证据**
  - `fs_stage0.c:831-846` `path_ok` 不含 `o_seq_gaps/o_ssrc_changes/o_payload_mismatch/o_ts_jumps`；仅 912-939 写 JSON `oracle.ok`（且不带 seq_gaps/ts_jumps），`run_stage0.sh` 无 JSON schema 校验/汇总/断言脚本，不会因 `oracle.ok=false` 或 payload mismatch 失败。
  - `stage0-report.md` §5：ticking `ts_jumps=16–181` 而 `oracle.ok=true`；oracle 只检查版本/PT/长度/seq 连续/ts 步进/SSRC 不变/payload 固定模式，不比对 legacy vs new-dataplane 的映射字段；`bad_version/bad_pt/bad_len` 门禁在 path_ok，ssrc/payload/seq 不在。
  - 报告说“阶段 1 扩展 oracle”并列出 sendto 失败/畸形包/负向 eligibility/并发路由/RTCP/DTMF 负向；当前数据无法证明这些门禁已落地。
- **影响**
  - 阶段 1 若出现 payload mismatch/SSRC 变化/seq 异常，运行仍以 0 退出并可能被汇总为通过；ticking 时间戳差异未定义允许范围会导致差分 oracle 误报或假阴性；F15“失败证据/退出码”不足。
- **修复建议**
  - 把 oracle.ok 全部门禁字段接入 `path_ok`/进程退出码（对已知 legacy ticking ts_jumps 用基线配置显式允许范围并单独标记，不静默忽略）；`run_stage0.sh` 用 schema 校验器解析 JSON、校验 `path_proof.ok && oracle.ok`、校验实际 pps 偏差/丢包/peer errors、失败非零退出且保留原始 JSON/日志。
  - 阶段 1 落地真实 legacy proxy vs new-dataplane 差分 oracle：同输入流逐包比较 payload/PT/SSRC/seq 映射/marker/ts；加入报告 §5 所列所有 negative/failure/churn/RTCP 用例；oracle 结果与失败证据纳入 CI/QA 门禁。

#### B-6 [Major] Stage0 JSON/环境/复现缺少 schema、二进制与构建身份、per-run 噪声/全部必报指标

- **证据**
  - `stage0-data/env.txt` 仅含 date/git/host/cpu/cores/loadavg（启动时一次）/ulimit/cc；无 CFLAGS/configure 参数/SDK 版本/二进制 hash/libfreeswitch.so 路径或 checksum；`build_stage0.sh` 不校验 `libfreeswitch.la` 来源 commit（允许连到不同 build）；
  - JSON 无 `schema_version`、无 per-run loadavg/timestamp、无 sender CPU/实际发送预算、无 kernel UDP drop/SO_RCVBUF 实际值；无 p50/p99/p999 延迟、无 syscall/pkt（recv/send/epoll/kevent 分类）、无 RSS/leg、无 qdisc/loopback 说明；`run_stage0.sh` 固定 floor 端口 45601–45603 且覆盖 `floor.jsonl`/JSON 无失败保留/汇总脚本。
  - `stage0-report.md` §2 诚实列出“未经过 SIP/sofia、未测 RTCP/DTLS/SRTP/录音、笔记本噪声”；这些限制可接受，但与 v2 §9.2/§9.1 必报指标相比仍缺项。
- **影响**
  - 其他机器/评审者无法验证正确二进制被链接（可能误用旧 build），无法复核噪声有效性、syscall/延迟/RSS 要求，失败 run 不能留证；F1/F6/F7/F14/F15 仍部分关闭，不能作为最终冻结协议。
- **修复建议**
  - 冻结 JSON schema v1：每 run 必填 host/OS/kernel/CPU/负载/频率、commit/二进制 sha256/CFLAGS/库路径、sender actual_pps/errors/CPU、FS rx/tx/drop、oracle/path_proof 全字段、syscall/pkt 分类（Linux perf/eBPF，macOS 标注不可用并给替代）、RSS、p50/p99/p999、ctx、idle；`run_stage0.sh` 做端口动态分配、失败保留独立目录、schema 校验和汇总；Linux 用同一 schema 跑。
  - 路径证明补充动态库身份/调用链断言（如链接的 `switch_ivr_multi_threaded_bridge`/`switch_core_media_read_frame` 符号/版本日志），阶段 1 加 `FAST_RELAY` lane 计数与会话无媒体帧读取证明；补真实 SIP/sofia smoke 单独报告。

#### B-7 [Minor] Stage0 报告数据点/标签/文档一致性需修正

- **证据**
  - `stage0-report.md` §3.2 的 500-call `normal ticking` idle cores 4.50 > load cores 3.73，报告归因于单次噪声，但表格仍以高亮/结论使用该值；`calls500-proxy-ticking.json` path_proof 显示 `proxy_flag_legs=1000, timer_legs=0`，而 `run_stage0.sh` 配置名 `proxy ticking` 明确误导；
  - v3 §1 写“按 §9 分平台校准”，但 v3 只有 §1–§8，无 §9；Stage0 report §4 的绝对值目标（≤7.5 µs/rx-pkt、≤0.037% core/leg、≤0.38 cores/1000 legs）未在 v3 §7 显式引用为待 Owner 确认项；
  - v3 删除了 v2 的 batch=1/EAGAIN/maxevents/config 等 I/O 条款但头部仅说“冲突处以本文件为准”，未列继承关系，可能被实现侧遗漏（亦见 I/O 报告 I-6）。
- **影响**
  - 基线配置/阈值口径不可追溯；评审修改可能漏传 v2 已冻结的 I/O 约束；Owner 决策与 v3 验收阈值脱节。
- **修复建议**
  - 报告表改名 proxy_media(no-timer)，注明显式配置；对 500-call ticking 加“噪声/单次”标记并重跑；v3 修正 §9→§7 引用并列出 v2 继承条款；将 Stage0 report §4 的阈值表与 Owner 决策模板原文纳入 v3 附录，明确阶段 1 启动条件为 Owner 签字。

### 3. 第三轮基准结论与更新 verdict

**更新 verdict：ACCEPT WITH CHANGES（Stage0 已从“无可执行证据”推进到真实 harness/数据，足以证明旧 standalone 数字不可作验收且 macOS notimer/proxy 10x 与 floor 冲突；但校准/基准门禁尚未达到可冻结阶段 1 验收协议的程度）**

关键未关闭项（按阻塞优先级）：
1. **B-1 floor 口径**：需 production-like lane floor（多 socket/kqueue/epoll/paced/头改写/lossless）替换 single-socket 过载丢包 blast；在此之前不能宣称 ticking 10x“理论上界 11.6x 可达”；
2. **B-2 统计证据**：恢复 ≥5 次重复/交错/受控主机/per-run 噪声与有效 run 规则，重新测量阈值（尤其 7.48 µs）后再交 Owner 冻结；
3. **B-3 负载范围**：明确 1000 calls/2000 legs → 500 calls/1000 legs 变更与 Owner 批准，Linux 补 1000 calls、5000 legs（或明确降档理由与外推边界）；提高 harness `MAX_CALLS`；
4. **B-4 分母口径**：冻结 `cpu_us_per_rx_pkt` 是 FS 入向 RX 还是 peer 收到转发，JSON 改名/同口径比较；
5. **B-5 门禁**：oracle 全字段（含 seq/SSRC/payload/ts 规则）纳入退出码与 run 脚本，阶段 1 落地 legacy vs new 差分 oracle；
6. **B-6 schema/复现/指标**：补 JSON schema、构建/二进制身份、per-run 环境、syscall/RSS/延迟/丢包分层、动态端口、失败留证；
7. **B-7 文档一致性**：proxy 命名、§9 引用、v2 条款继承、Owner 阈值确认文档化。

上述 1–5 修正并取得 Owner 阈值确认后再进入阶段 1 编码验收；Stage0 现有数据可作为初步校准与 harness 骨架证据保留（其诚实声明的限制如未走 SIP、未测 RTCP/DTLS/SRTP/录音、5000 legs 外推均成立，但不能替代上述门禁）。

---

## 第四轮聚焦复审（v4）

复核对象：`docs/review/media-dataplane/redesign-v4.md`（566 行，
`2026-12-15 09:18`）、`stage0-report.md`（187 行，`08:39`）、
`stage0-linux-report.md`（308 行，含 §7 多 lane floor，`09:22`）、
`docs/review/media-dataplane/stage0-data/`、`stage0-data-linux/`
（含 24 个 Stage0 JSON、`floor.jsonl`、`lane-floor.jsonl` 11 条、`env.txt`、
`logs/`）及 `tools/media-plane-bench/{fs_stage0.c,net_floor.c,lane_floor.c,
build_stage0.sh,run_stage0.sh,run_linux_stage0.sh,conf/}`（只读审查，未重新
运行基准，未修改源码/设计）。基线：`831329c032`。本轮特别核对：同语义基线、
统计有效性与有效 run、floor 方法学（含新 lane_floor 的 2000/5000 calls /
500kpps 档与 latency bucket）、负载规模口径、主指标分母、oracle/exit code/
run 脚本门禁、JSON schema/构建身份/失败证据、文档一致性。

### 1. G1..G7 / B-1..B-7 逐项关闭状态

| Finding | 第四轮状态 | v4 / 工具 / 数据的证据与残余 |
|---|---|---|
| **G1 基线同语义对齐** | **已关闭（设计层）** | v4 §8.1（446-460 行）明确阶段 1 主验收基线唯一为同语义 `proxy_media legacy`（RTCP-off/on 同配置矩阵），normal ticking/notick 仅作跨阶段/产品参考；Owner 2026-12-15 追认 10x 不放宽、不降档，生产档 2000/5000 calls 10x 为目标（451-460 行）。残余为历史报告不一致（B4-08），不改变设计结论。 |
| **G2 统计有效性/重复/有效 run** | **部分关闭（规则已写，证据/工具未落地）** | v4 §8.1（466-476 行）加入每模式 legacy/new ≥5 次交错、cooldown、loadavg1_start/end、有效 run 规则、median/min–max/IQR/95% CI、保守下界与无效 run 剔除。但 Stage0 生产档 2000/5000 calls 仍各仅 1 次；`stage0-linux-report.md:34` 把 24 次都称“有效测量”，其中 5000 normal notick `tx_pps=474885/500000`（-5.0%，41-42、167 行）违反“目标 pps 偏差 ≤1%”规则；`run_linux_stage0.sh` 未计算/记录有效标记；loadavg/pps 规则本身仍需细化（B4-02、B4-03）。 |
| **G3 floor 方法学（含新 lane_floor）** | **部分关闭（naive 非物理墙已明确；新工具缺陷/矩阵不完整）** | v4 §8.2（492-511 行）正确把 `net_floor` flood 降为 raw syscall reference、epoll 降为同机 paced single-lane naive empirical floor，明确“不是物理墙”，并要求阶段 1 生产级多 lane floor 覆盖 1000/4000/10000 sockets、真实 200k/500kpps、epoll/recvmmsg+sendmmsg/busy-poll/io_uring/AF_XDP 评估、syscall/批大小/丢包/p99。新增 `lane_floor.c` + 11 条 `lane-floor.jsonl` 覆盖 4000/10000 legs（2000/5000 calls）500kpps epoll/mmsg 与粗粒度 p50/p99 buckets，但存在计数/拓扑/延迟口径缺陷、未接入脚本/构建、缺 1000 legs 与 busy-poll/io_uring/AF_XDP（B4-04、B4-05）。 |
| **G4 负载规模口径** | **基本关闭（口径冻结；多重复/压力档残留）** | v4 §8.1（461-465 行）冻结 `calls=1 bridge pair=2 legs=2 sessions`、50pps/leg、20ms PCMU/PCMA、生产档 2000 calls=4000 legs=200kpps、5000 calls=10000 legs=500kpps，区分实测/外推档；`fs_stage0.c:46-47` 已改为 `MAX_CALLS 5000/MAX_LEGS 10000`（B-3 的 800 限制已移除），Linux 已有 100/500/2000/5000 calls 数据。残余：2000/5000 仅 1 次重复、1000 calls 未测、10ms ptime 压力档未在 v4 §8.1 显式列为范围外/后续项、macOS 报告仍要求 Owner 决策（B4-02、B4-08、B4-09）。 |
| **G5 指标/syscall/RSS/p99/RTCP** | **部分关闭（契约已定；Stage0/工具未落地）** | v4 §8.1/§8.3（477-490、529-535 行）把 syscall/pkt 分类、RSS 峰值/稳态/每 leg、p50/p99/p999（peer 共享 ring 时间戳按 seq 配对）、RTCP-off/on 双矩阵、丢包分层、ctx、idle、valid 字段列入 JSON schema v1。当前 Stage0 JSON 仍无 syscall/p50/p99/RTCP 基线；`lane_floor` 仅有 floor 的幂次桶 p50/p99（非 FS 路径、无 p999/精确分位）；RTCP-on Stage0 基线仍缺（B4-04、B4-05、B4-07、B4-09）。 |
| **G6 oracle/exit code/run 脚本门禁/JSON schema/构建身份/失败证据** | **未关闭（实际工具与报告存在实质缺口/失实声明）** | v4 §8.3（513-545 行）写出了阶段 1 必须落地的门禁、schema v1 与失败证据契约，§9 也明确 Stage0 骨架不满足最终硬门禁；但当前 `fs_stage0.c` 仍把 `seq_gaps` 排除在 `path_ok` 和 `oracle.ok` 外，`ssrc_changes/payload_mismatch` 不进入 `path_ok`/退出码，`oracle.ok` 也不含 `ts_jumps`；`stage0-report.md:83-85` 却被声称“seq gap/SSRC/payload 纳入 path_ok 与退出码”与代码不符；`run_linux_stage0.sh` 不解析 JSON、不校验 pps/loadavg/loss/oracle、固定端口并覆盖数据目录、无失败证据留存，`build_stage0.sh` 不构建 `lane_floor`；工具/数据目录在 git 中未跟踪（B4-01、B4-07）。 |
| **G7 文档/标签一致性** | **部分关闭** | v4 §8.4（547-552 行）统一命名 `normal ticking`/`normal notick`/`proxy_media(non-timer)`，说明历史 `proxy-ticking` 文件名保留但标注 `timer_legs=0`，修正 §9 引用并显式列出 v2 I/O 继承条款，要求 Owner 阈值签字模板。残余：`stage0-report.md` 未同步 Owner 2026-12-15 不放宽决定仍给降档选项；`stage0-linux-report.md` §5 表仍写“不可达/不可承诺”、§6 标题重复、§7 表含数据文件中不存在的“前期数据”行且漏列 lossy 行；`stage0-report.md:83` 门禁声明失实；v4 自身有 `heartbeart`/`另 گزارش` 笔误（B4-08）。 |
| **B-1 net_floor/生产级 lane floor** | **部分关闭** | v4 §8.2 已将原 net_floor flood/epoll 明确降格且禁止作为物理墙；新增 `lane_floor.c`/`lane-floor.jsonl` 提供 2000/5000 calls 多 lane 与 recvmmsg/sendmmsg 实测（见 §2 数据核对）。但 lane_floor 存在 epoll 发送失败计作成功、未输出 `tx_errors`/drop、mmsg 空调用异常未计数、发送 fd 拓扑为同腿 hairpin、延迟仅幂次下界桶、缺 1000 legs/busy-poll/io_uring/AF_XDP、未接入 build/run 脚本，原 `net_floor` flood 仍无发送错误/有效 run 门禁（B4-04、B4-05）。 |
| **B-2 高负载单次校准/重复/区间** | **部分关闭** | v4 §8.1 规则补齐（≥5 次交错、loadavg/pps/path/oracle/sender errors 有效规则、median/IQR/CI）；但既有 Stage0 数据与报告未更新（2000/5000 单次、5000 notick pps -5% 仍称有效、mac 500 单次高 loadavg），runner 无有效标记/汇总（B4-02、B4-03）。 |
| **B-3 1000→500 calls 范围变更/5000 legs** | **基本关闭** | v4 §8.1/§8.3 显式给出规模换算、生产档 2000/5000 calls 实测目标、Linux 有 100/500/2000/5000 calls 数据、harness 移除 `MAX_CALLS=800`（现 `MAX_CALLS=5000`/`MAX_LEGS=10000`）；5000 legs/calls 定义与 mac 线程上限限制也写明。残余为生产档重复次数不足、1000 calls 待补、10ms ptime 未定义（B4-02、B4-09）。 |
| **B-4 主指标分母** | **部分关闭（v4 设计已冻结；实现/字段/计数点未同步）** | v4 §8.1（477-486 行）明确主指标 `cpu_us_per_peer_forwarded_pkt`=FS `RUSAGE_SELF` CPU / measure 窗口 peer 收到且逐包校验通过的转发 RTP 包，明确旧名是兼容别名、同时报 `cpu_us_per_fs_rx_valid_pkt`、processed 双计不作 10x 判据、失败注入单列。v4 的“peer_forwarded”定义本身清楚；但当前 `fs_stage0.c` 只输出 `cpu_us_per_rx_pkt`/`cpu_us_per_processed_pkt`，`drx` 取 `rx_total` 且在 oracle 校验前自增，不能代表“校验通过”；窗口 tx/rx 与 cumulative oracle 字段混用（B4-06）。 |
| **B-5 oracle 全字段/差分 oracle/退出码** | **未关闭（实际工具）** | v4 §8.3（518-528、539-545 行）写出完整结构门禁、seq_gaps 不得排除、proxy/fast ts_jumps=0、差分 oracle 与 negative 矩阵；v4 同时明确这些是阶段 1 前置改造。但当前 `fs_stage0.c:897-899,1007-1008,1030` 门禁不完整（见 B4-01），`stage0-report.md:83` 声称已纳入与代码相反；`run_linux_stage0.sh` 无 JSON 校验/失败即停；差分 oracle/negative 用例尚未实现。 |
| **B-6 schema/构建身份/复现/失败证据** | **部分关闭（设计契约已写；Stage0 工具/入库未落地，v4 §8.3/§9 要求阶段 1 测量前先完成）** | v4 §8.3（529-538 行）定义 schema v1 与 runner 门禁；但当前 JSON 无 `schema_version`/commit/binary/lib sha/CFLAGS/config/有效标记/失败原因/分层 drop/RTCP/syscall/p99；Linux env 仅有 libfreeswitch sha256，mac env 无 lib sha/CFLAGS；`tools/media-plane-bench/` 与 `docs/review/media-dataplane/` 在 git status 中均为 `??` 未跟踪，仅记录核心 commit `831329c032`；mac `fs_stage0` 二进制 `08:35` 旧于 `fs_stage0.c` `09:00`（JSON 也无 `peer_workers`），无二进制 hash 可验证对应关系；run 脚本固定端口/覆盖数据/无失败证据（B4-07）。 |
| **B-7 文档/标签/数据点一致性** | **部分关闭** | v4 §8.4 已处理 proxy 命名、§9 引用、v2 I/O 继承；但 Stage0 两份报告未同步 Owner 不放宽决定与有效 run 判定，lane-floor 报告表与 JSONL 不一致，`stage0-report.md:83` 门禁声明与代码相反，v4/报告有笔误与重复标题（B4-05、B4-08）。 |

### 2. 新 lane_floor 多 lane / recvmmsg+sendmmsg 数据核对（2000/5000 calls，200k/500kpps）

原始 `stage0-data-linux/lane-floor.jsonl` 共 11 条（`legs` 仅 4000/10000；
`lanes` 1/2/4/6/8；`mode` epoll/mmsg，batch=16；`pps_per_fd=50`；
`seconds=2`；无 warmup 字段但代码 warmup 默认 1s、实际 JSON 无 warmup 记录）：

- **2000 calls / 4000 legs / 200kpps**：
  - epoll lanes=2：`tx=399995, rx=400008`（≈lossless；events 599723 > rx，约
    1.5 events/pkt，异常见 B4-04），`cpu_us_per_offered_pkt=7.2568`，
    p50/p99 bucket 512/4096µs；
  - epoll lanes=1：`tx=400036, rx=284125`（约 29% 未收到），
    `cpu_us_pkt=7.0343`（除以 rx 已膨胀）、offered 口径 4.9965，p50 bucket
    524288µs——该条为过载丢包 run，却无 valid/loss 标记；
  - mmsg lanes=1：`tx=400103, rx=401825`（rx>tx，含 warmup 尾部/边界 backlog
    约 0.4%），offered 口径 4.9995µs，但 p50/p99 bucket 32768/65536µs
    （[32.8,131)ms 级，已覆盖 20ms ptime 多倍）；
  - mmsg lanes=2：`tx=400036, rx=400003`，offered 口径 7.3319µs，
    p50/p99 512/4096µs；但 `recvmmsg_calls=592849` 远大于 `rx=400003`（约
    19 万次空返回/EAGAIN 未单列，见 B4-04）。
- **5000 calls / 10000 legs / 500kpps**：
  - epoll lanes=4：`tx=999874, rx=1060549`（报告 §7 写 “500k (含 warmup
    backlog)”，raw rx_pps_actual=530274.5，比 offered 500k 高 6%，说明
    warmup/queue backlog 未排空且与 offered 口径混用），offered 口径
    7.8782µs，p50/p99 bucket 65536/131072µs（实际分位至少 65.5ms 级）；
  - epoll lanes=8：`tx=999922, rx=999954`（lossless），offered 口径
    10.8589µs，p50/p99 512/2048µs；
  - mmsg lanes=2：`tx=999989, rx=798737`（约 20% 丢包），offered 口径
    4.0075µs，p50/p99 262144/524288µs——该 lossy run 在报告表中列出但未标
    invalid；
  - mmsg lanes=4：`tx=1000129, rx=1003754`，offered 口径 7.9675µs，
    p50/p99 8192/32768µs（p99 bucket 实际区间 [32.8,65.5)ms > 20ms ptime，
    与“lossless”并列存在高排队延迟）；
  - mmsg lanes=6：`tx=999872, rx=1000004`，offered 口径 9.0607µs，p50/p99
    512/4096µs；
  - mmsg lanes=8：`tx=1000180, rx=999968`，offered 口径 10.6640µs，p50/p99
    512/2048µs。
- 报告 §7 表还存在：列出 `4000 mmsg lanes=4` 的“前期数据”行（2.80 cores /
  13.99µs），该行不在当前 11 条 `lane-floor.jsonl` 中；未列出 lossy 的
  `4000 epoll lanes=1`、`10000 epoll lanes=2` 行；声称 JSON 记录
  “recvmmsg/sendmmsg 调用、batch>1 比例”，实际只有 `recvmmsg_calls` 与
  `batches_gt1` 计数，无 sendmmsg 调用数、无错误/EAGAIN 数、无 loss/valid
  字段；无 peer CPU/peer tx_errors/peer workers/构建身份/端口/commit 字段。
- 结论核对：**同意 Owner/v4 口径——当前 naive 多 lane syscall floor
  （约 7.9–10.7µs/pkt 于 5000 calls lossless；4 lane epoll/mmsg 7.88/7.97µs
  略高于 proxy legacy 10x 目标 6.84µs）不是物理墙，不据此降档或改目标**；
  阶段 1 仍需真实 zero-copy lane + 生产级 floor 优化/实测证明 10x。但该
  lane_floor 原型必须先修正计数/拓扑/延迟/有效 run 与可复现问题，才能作为
  floor 证据使用；且 v4 §8.2 要求的 1000/4000/10000 三档、批量 sweep、
  busy-poll、io_uring/AF_XDP 评估仍未完成。

### 3. 残余 finding（B4-xx）

#### B4-01 [HIGH] `fs_stage0` oracle/exit code 门禁未闭合，且 Stage0 报告声明与代码相反；run 脚本无 JSON 门禁

- **证据**：
  - `tools/media-plane-bench/fs_stage0.c:897-899`：`path_ok=0` 仅由
    `!stats_in || !stats_out || legs_forwarded != nlegs || rx_meas <= rx_warm ||
    tx_meas <= tx_warm || o_bad_ver != 0 || o_bad_pt != 0 || o_bad_len != 0`
    等触发，**不包含** `o_seq_gaps`、`o_ssrc_changes`、`o_payload_mismatch`、
    `o_ts_jumps`、`tx_err_final`（`peer_tx_errors`）、`bad_final`（`peer_rx_bad`）。
  - `fs_stage0.c:1007-1008`：JSON `oracle.ok` 仅由
    `o_bad_ver/o_bad_pt/o_bad_len/o_ssrc_changes/o_payload_mismatch` 决定，
    **仍排除 `o_seq_gaps` 与 `o_ts_jumps`**；`fs_stage0.c:1030`
    `_exit(path_ok ? 0 : 1)` 只看 `path_ok`，所以 `oracle.ok=false`
    （SSRC/payload mismatch 时）仍可能以 0 退出；seq_gaps 则既不进
    oracle.ok 也不进退出码。
  - `docs/review/media-dataplane/stage0-report.md:83-85` 声称
    “oracle 结构门禁（版本/PT/长度/seq gap/SSRC/payload mismatch 为零）
    纳入 `path_ok` 与进程退出码”——与上述代码不符；`stage0-report.md:87`
    “所有最终运行 path_proof.ok == true 且 oracle.ok == true；实际 pps 与
    目标偏差 <1%”也已被 Linux 5000 normal notick -5% run 打破（见 B4-02）。
  - oracle payload 仍是每 leg 常量字节 `0x40+(gi&0x3f)`（`fs_stage0.c:421-424,
    463, 493-502`），1000/10000 legs 下按 mod 64 碰撞，不能检出跨腿同余类
    误路由；payload 未含 seq/leg 唯一 nonce，也不支持 PCMA PT 8（`bad_pt`
    只接受 `(rbuf[1]&0x7f)==0`，472-474 行）。v4 §8.3（518-528 行）要求
    唯一模式 + 逐 seq 期望表 + 参数化 PT，属于阶段 1 必须落地项。
  - `run_linux_stage0.sh` 不解析 JSON，不校验 `path_proof.ok`/`oracle.ok`/
    `tx_pps_actual`/`loadavg`/loss/peer errors；固定 floor 端口
    45601-45603 与 epoll 端口 34000-43300；`> "$DATA_DIR/env.txt"`、`: >
    floor.jsonl`、同名 JSON 直接覆盖；无失败时保留日志/perf/sched 证据的
    机制；`net_floor`/`lane_floor` 的 drop 不会使脚本失败。
- **影响**：v4 §8.3 要求的门禁（G6/B-5）目前并未在现有 Stage0 harness
  生效；无效/畸形包 run 可能以 0 退出并被当作基线；报告对已关闭项的陈述
  会误导阶段 1 验收实现。
- **修复建议**：将 `o_seq_gaps/o_ssrc_changes/o_payload_mismatch`（以及
  `tx_err_final/bad_final`、pps/loss 阈值）纳入 `path_ok` 与进程退出码；
  `oracle.ok` 纳入 `seq_gaps`，并按 mode 冻结 `ts_jumps`（proxy/fast 结构
  门禁=0；normal ticking 用显式允许字段/规则，不用忽略）：任何 structural
  gate 失败必须非零退出；升级 payload 为含 leg/seq/nonce 的唯一模式并支持
  PCMU/PCMA PT 参数化；`run_stage0`/`run_linux` 增加 schema 校验器、逐 run
  断言、失败即停非零退出、独立失败目录与 JSON/日志/perf/sched 留存、动态
  端口与不覆盖已有数据；同步修正 `stage0-report.md:83-87` 的失实描述。

#### B4-02 [HIGH] Stage0 统计有效性与重复不满足 v4 规则，且无效 run/floor 被报告为有效

- **证据**：
  - v4 §8.1（466-472 行）规定主验收档每模式 legacy/new ≥5 次交替、有效
    run 需 `loadavg1_start <= max(2.0, 0.25*ncpu)`、目标 pps 实际偏差 ≤1%、
    path_proof/oracle 全绿、无未声明丢包/错误、sender `tx_errors=0`，无效
    run 剔除并记录，报告 median/min-max/IQR/95% CI。
  - `stage0-linux-report.md:34` 称完成“24 次有效测量”，但同报告 41-42、
    167 行显示 5000-call normal notick `474885/500000`（-5.0%）——按 v4
    规则应为无效 run；24 个 JSON 中 100/500 calls 各 3 次，2000/5000 calls
    各仅 1 次（目录/报告 §3.3/§3.4），远低于主验收 ≥5 次。
  - macOS `stage0-report.md:68` 500 calls 单次，JSON `loadavg1_start` 达
    25.96（10 核阈值 max(2,2.5)=2.5 应无效）；报告自认高负载噪声。
  - `lane-floor.jsonl` 含多条约 20–47% 丢包/过载 run（4000 epoll lanes=1
    rx 284125/400036；10000 epoll lanes=2 rx 526963/1000157；10000 mmsg
    lanes=2 rx 798737/999989），JSON 无 valid/loss 字段；报告 §7 表选择性
    省略其中两条。
  - `run_linux_stage0.sh` 没有有效 run 判定、无效原因记录或 median/IQR/CI
    汇总输出；现有 Stage0 JSON 亦无 `valid`/`acceptance`/`invalid_reasons`
    字段，v4 §8.1（473-476 行）要求的 quick run `acceptance:false` 标识
    未在数据中体现。
- **影响**：在未满足重复/有效 run 规则的数据上冻结阈值会重演第三轮
  G2/B-2 风险；把 pps -5% 与 lossy floor 报作有效会使阶段 1 校准不可复现。
- **修复建议**：在 harness JSON 与 runner 中实现有效 run 计算及
  `valid/acceptance/invalid_reasons` 字段，对现有 Stage0 数据按 v4 规则
  重新标注（至少将 5000 normal notick 与 lossy floor/lane-floor run 标为
  invalid；诊断数据标 `acceptance:false`）；阶段 1 主验收在 2000/5000 calls
  上按 ≥5 次 legacy/new 交替、cooldown 重跑，记录每次 loadavg/pps/loss/
  sender errors，输出 median/min-max/IQR/95% CI；不得以单次/最佳值冻结
  阈值；修正两份报告的“24 次有效”“所有 pps <1%”等结论。

#### B4-03 [MEDIUM] v4 有效 run 规则本身需精确化（loadavg/pps/window/CI 判定）

- **证据**：
  - v4 §8.1 第 468-470 行 `loadavg1_start <= max(2.0, 0.25*ncpu)`：在 80
    核 Linux 上阈值 20，环境 `stage0-data-linux/env.txt` 起始 loadavg 19.93
    也仅算“临界有效”；`fs_stage0` 的 5000 calls 使用 10 个 peer worker
    子进程，它们本身也计入 loadavg（报告 105-112 行），未扣除/说明；
    仅记录 start/end（JSON `loadavg1_start/end`），未记录测量窗口最大
    负载/可用 CPU/频率/热状态；mac 报告显示 end 可因自身线程/残留升至
    49.14（`stage0-report.md:102`）。
  - “目标 pps 实际偏差 ≤1%（不能达目标则无效）”：Stage0 同时输出
    `tx_pps_actual` 与 `rx_pps_actual`，未指定校验哪个/如何容忍 warmup
    尾部 in-flight 差（5000 proxy tx 499488 vs rx 500193；10000 epoll l4
    rx 530kpps > offered 500kpps）。
  - “阈值冻结用保守下界（baseline 低分位对应更严格目标）或明确规则”
    尚未给出可执行的判定公式（例如对 legacy/new 各取哪个分位、是否要求
    new 的 95% CI 上界 ≤ legacy 的保守下界/10、n=5 时 CI 用 t/bootstrap
    还是 min/max、离群 run 剔除规则）。
  - v4 §8.1（473-476 行）窗口 ≥4s measure/≥2s warmup/≥10s idle 与现有
    Stage0 2/1/1s 不同，且现有 JSON 无 acceptance 级别/方案字段；v4 说
    “或 Owner 书面同意缩短并记录”但尚无书面记录。
- **影响**：规则在实现者/QA 处仍可被不同解释，导致通过/失败判定争议。
- **修复建议**：在 v4 附录或实现文档冻结明确规则：记录 measurement 窗口
  loadavg 最大/均值与 CPU busy/频率（可测时），明确 own peer worker 是否
  豁免或计入（建议记录但不把 peer 自身负载误判外部干扰，同时保留总
  loadavg 门槛）；pps 以 offered/`tx_pps_actual`（以成功发送计）与
  `peer_rx_forwarded` 双口径分别设 ±1% 门槛并规定 drain/边界；明确主指标
  验收公式（例如 new 的保守统计量 ≤ baseline 保守统计量 /10）与 CI 计算
  方法、离群剔除规则；窗口缩短需 Owner 书面记录否则按 4/2/10s 执行；诊断
  run 必须写 `acceptance:false`。

#### B4-04 [HIGH] 新 `lane_floor` 工具实现/计数/拓扑缺陷，矩阵不完整且未接入构建与运行脚本

- **证据**：
  - `tools/media-plane-bench/lane_floor.c:171`：
    `if (s == n) la->tx++; else la->tx++;`——epoll 模式下 `sendto` 失败
    （EAGAIN/ENOBUFS/其他错误）也计为 `tx`，且无 `tx_drops`；`tx_errors`
    在 shared 结构（42 行）和 peer sender（309 行）累加，但 main 的 JSON
    输出（438-450 行）**从未读取或打印 `tx_errors`**。
  - mmsg 模式（191-209 行）：`got` 中包含短包（<12B 被 `continue`），
    `out_m` 对应槽位保持零初始化，仍用 `sendmmsg(..., got)` 提交，可能
    发送零长/未准备报文；只统计 `recvmmsg_calls`，无 `sendmmsg_calls` 计数。
  - `lane-floor.jsonl` 中 `recvmmsg_calls` 异常大于接收包数：
    4000 legs/2 lanes mmsg `recvmmsg_calls=592849`、`rx=400003`；
    10000 legs/8 lanes mmsg `recvmmsg_calls=1496745`、`rx=999968`（约
    50 万次调用无有效包返回，EAGAIN/error 未计入、未解释）；epoll 4000
    legs/2 lanes `events=599723`、`rx=400008`（约 1.5 events/pkt），也提示
    事件/错误计数未区分；这些都会直接影响 syscall/pkt 与 events/poll 结论，
    而报告 §7（275 行）还称 JSON 记录 “recvmmsg/sendmmsg 调用、batch>1
    比例”（实际仅 `recvmmsg_calls`/`batches_gt1` 计数，无比例、无 sendmmsg
    调用数、无错误/EAGAIN 数）。
  - 拓扑：`lane_floor.c:157-170, 202-206` 从 `g_fs_fd[gi]` 接收后，用**同一
    个 `fd=fs_fd[gi]`** 发往 `g_peer_addr[partner=gi^1]`；真实 pair relay
    是 leg A socket 收到后经 partner leg B 的 socket（本地端口 B）发往 B
    peer（v4 §3 还要求锁定源 sockaddr/端口）。当前 peer receiver 不校验源
    地址/端口，故 floor 实际是“同 fd hairpin”模型，源端口与真实 pair
    bridge 不一致；与报告/注释“经同一 fd 发回对端 peer”的简化一致，但
    会在 peer 源校验/alias 语义上低估真实路径要求，且未注明该偏差。
  - 延迟与统计：`lat_buckets` 只保存 64 个 2 的幂桶，输出
    `p50_bucket_us/p99_bucket_us`（`1ULL<<b`，是所在幂次桶的下界，真实
    延迟在 [2^b,2^(b+1))）；无 p999、无 min/max/直方图/精确分位；延迟样本
    仅在 peer 收到 `n>=20` 且 v2 时计；4000 epoll lanes=1 p50=524288µs、
    10000 mmsg lanes=4 p99=32768µs（实际区间到 65.5ms，超过 20ms ptime）；
    报告 §7 表头称“p50/p99 bucket (us)”、文字“32–65ms”等表述易被读成
    上界；`cpu_us_pkt` 用 `drx`（peer rx，含逻辑上不完整/循环队列边界），
    lossy run 的分母失真，虽同时给 `cpu_us_per_offered_pkt`，但 JSON 未给出
    loss/valid 字段。
  - 矩阵/接线：`lane-floor.jsonl` 只有 4000/10000 legs，无 1000 legs（500
    calls）；仅 epoll/mmsg（batch=16），无 batch 1..32 sweep、无 busy-poll、
    无 io_uring/AF_XDP 原型或评估；`build_stage0.sh` 只构建 `net_floor`
    （64-67 行），不构建 `lane_floor.c`；`run_linux_stage0.sh` 不运行
    lane_floor；JSON 无 commit/binary sha/CFLAGS/端口/peer workers/peer CPU/
    warmup/valid 字段，无法从数据目录复现（也无运行命令保存）。
  - 报告 §7 把 `4000 mmsg lanes=4` 标为“前期数据”但当前 11 条 JSONL
    无此条；又有两条 lossy run 未列入表。
- **影响**：新 floor 数据不能直接作为阶段 1 production-like floor 基线或
  “2000/5000 calls 500kpps 已测得/可复现”的证据；计数缺陷可能错误估计
  丢包、syscall/pkt 与延迟，sink/peer 模型偏差会低估真实 lane 门槛。
- **修复建议**：修正 `lane_floor.c` 的 tx/drop/错误统计（`sendto`/
  `sendmmsg` 失败单独计 drop/errors 且不虚增成功 tx；输出 `tx_errors`/
  `sendmmsg_calls`/EAGAIN/空调用计数；修复 mmsg 短包 out_m 组包）；按真实
  pair 拓扑改为从 partner leg socket 发送并让 peer 校验源地址/端口（或明确
  文档化为简化模型并给乐观偏差说明）；把延迟改为精确定义的分位/直方图
  （至少 p50/p99/p999、min/max、窗口 drain 与单位），并标记 lossy run
  invalid/排除；补齐 1000/4000/10000 legs、batch sweep、busy-poll 与 io_uring/
  AF_XDP 评估（按 Owner 要求继续优化、10x 不放宽不降档，不以当前 naive
  lane_floor 作为物理墙或降档依据）；把 lane_floor 接入 build/run 脚本并
  记录完整构建/端口/peer/valid 元数据；报告只列 JSONL 中可追溯的运行，
  注明每条的 loss/valid 与 latency bucket 语义。

#### B4-05 [MEDIUM] lane_floor 数据/报告一致性、latency bucket 与“lossless”标签不严谨

- **证据**：`stage0-linux-report.md` §7（272-308 行）称 JSON 记录
  “recvmmsg/sendmmsg 调用、batch>1 比例、p50/p99 延迟近似下界”，实际
  `lane_floor.c:438-450` 仅输出 `recvmmsg_calls`/`batches_gt1` 与
  `p50_bucket_us/p99_bucket_us`，无 sendmmsg 调用数/比例字段/错误计数；
  §7 表包含 JSONL 不存在的 `4000 mmsg lanes=4` 行（“前期数据”），并省略
  lossy 的 `4000 epoll lanes=1` 与 `10000 epoll lanes=2` 行；10000 epoll
  lanes=4 raw JSON `rx=1060549`（rx_pps_actual=530274.5），报告写
  “500k (含 warmup backlog)”并观察称“4 lane epoll/mmsg 可 lossless”，
  与 raw 数值/未 drain 边界不一致；`lossless` 无明确定义/阈值；报告
  §7 未给端口/命令行/构建 sha/commit/CFLAGS/peer workers/peer CPU，且
  lane_floor 表与 `lane-floor.jsonl` 11 条无法逐行对应。
- **影响**：读者无法区分实测/受 warmup 影响/丢包 run，也无法复现；
  latency 幂次桶只给下界会被误用为精确 p99。
- **修复建议**：报告表逐条对应 JSONL（含 invalid/loss 列、准确 raw
  offered/rx/drop、bucket 区间语义 [2^b,2^(b+1)) 或改精确分位），记录
  复现命令/端口/构建 hash/peer 配置；明确 warmup 后清空队列/drain 边界，
  不得把含 warmup backlog 的 run 标 lossless；把报告声明与 JSON 实际字段
  对齐（或补字段）。

#### B4-06 [MEDIUM] 主指标分母/计数点实现未同步：`drx` 非“校验通过”包，窗口与累计字段混用

- **证据**：
  - v4 §8.1（477-486 行）冻结主指标分母为 `peer_rx_forwarded`（peer 收到
    并逐包校验通过的转发 RTP 包），并要求输出 `fs_rx_rtp_valid`、
    `fs_tx_rtp_attempt/success/drop`、各层 drop、旧字段为兼容别名、另报
    `cpu_us_per_fs_rx_valid_pkt`、processed 双计不作 10x 判据。
  - `fs_stage0.c:911-915` 计算 `us_per_rx = cpu_us / drx`，`drx = rx_meas -
    rx_warm`（peer `rx_total` 窗口差）；但 `child_run` 在
    `fs_stage0.c:464` 先 `rx_total++`，随后才做 `bad_pt/bad_len/seq/ssrc/
    payload` 检查（472-503 行），因此 `drx` 统计的是所有 v2 长度≥12 的包，
    不是“逐包校验通过”的包；`stage0-linux-report.md:43` 写“分母为 peer
    收到并校验的转发包 drx”与代码不符（当前数据 oracle 全 0 时数值近似
    但失败/畸形场景会偏离）。
  - JSON `tx_packets/rx_packets`（`fs_stage0.c:944-945`）是 measure 窗口
    的 `dtx/drx`，而 `oracle.rx_packets`（1009 行）是包含 warmup/idle 的
    `rx_final` 累计；命名未区分窗口/累计；JS 无 `fs_rx_rtp_valid` /
    `fs_tx_rtp_attempt/success/drop` / `peer_rx_forwarded` / 分层 drop
    字段，主指标新名未输出。
  - `path_proof` 的 `peer_tx_errors/bad_final` 未进入 exit gate（B4-01）。
- **影响**：分母“peer_forwarded/validated”与 CPU 分子口径在丢包/畸形/失败
  注入场景可能分离；窗口/累计混用会误读验证结果。
- **修复建议**：在 child peer 校验完成后再累加 `peer_rx_validated` 并单独
  输出 `peer_rx_v2/peer_rx_validated`（oracle 失败计数单列）；FS 侧增加
  `fs_rx_rtp_valid`、`fs_tx_attempt/success/drop` 及各层 drop 计数；明确
  所有统计为 measure 窗口差分或标 cumulative；主指标字段按 v4 命名输出
  `cpu_us_per_peer_forwarded_pkt`，旧名保留兼容并注明别名；失败/过载注入
  run 单列 per-pkt/drop、不混入 lossless 主指标；同步报告措辞。

#### B4-07 [MEDIUM] JSON schema v1/构建身份/失败证据未落地；工具/数据未入库，mac 数据旧于源码

- **证据**：
  - `fs_stage0.c:929-989` JSON 无 `schema_version/run_id/timestamp`、
    commit、binary/lib sha256、CFLAGS/config snapshot、`fs_rx_rtp_valid`、
    分层 drop、syscall/pkt、per-leg RSS（仅 `fs_maxrss_kb`）、p50/p99/
    p999、RTCP config/stats、acceptance/valid/invalid reason；mac JSON
    无 `peer_workers` 字段；Linux JSON 有 `peer_workers` 但无上述字段。
  - `stage0-data/env.txt`（mac）仅 date/git/host/cpu/cores/loadavg/ulimit，
    无 libfreeswitch sha256/CFLAGS；`stage0-data-linux/env.txt` 有
    `libfreeswitch_sha256` 但无 `fs_stage0` 二进制 sha、net_floor/lane_floor
    二进制 sha、CFLAGS/compiler/依赖版本；`build_stage0.sh` 不记录/校验
    链接库来源 commit（Linux 仅靠 `ZIG_DIR`/自动探测）。
  - `git status --short`：`?? tools/media-plane-bench/` 与
    `?? docs/review/media-dataplane/` —— 基准工具、配置、原始数据均未
    纳入 git；`stage0-report.md:3`/`stage0-linux-report.md:3` 只写核心
    baseline `831329c032`，无法从该 commit 重建 harness/数据。mac
    `tools/media-plane-bench/fs_stage0` 时间 `08:35` 早于 `fs_stage0.c`
    `09:00`，且 mac JSON 无 `peer_workers`，无二进制 hash 无法证明
    数据对应源码版本。
  - `run_stage0.sh`/`run_linux_stage0.sh` 固定端口并覆盖 `env.txt`/
    `floor.jsonl`/JSON，无 schema 校验、无失败运行独立目录/日志/perf/
    sched 证据保留；`run_linux_stage0.sh` 不构建/运行 lane_floor。
- **影响**：其他机器/评审无法验证正确二进制/编译选项被链接、无法复核
  noise/有效性、失败 run 不能审计；F15/G6/B-6 的复现门禁仍不满足。
- **修复建议**：按 v4 §8.3 实现 schema v1 与校验器（阶段 1 测量前），
  所有字段含 commit+harness hash+CFLAGS/config+binary/lib sha256+per-run
  host/CPU/频率/负载/affinity/offered/actual pps/sender CPU+errors/FS rx/
  tx/drop/RTCP/syscall/RSS/p50-p99-p999/ctx/idle/valid+invalid_reasons；
  build/run 脚本记录并校验库/二进制身份，动态端口、不覆盖、失败保留
  目录与日志/perf/sched 证据；将 `tools/media-plane-bench/` 与
  `docs/review/media-dataplane/` 基准工具/数据提交入库或至少登记哈希/
  清单，并用当前源码重新构建/重跑 mac 数据以消除版本不一致。

#### B4-08 [MEDIUM] 文档与 Owner 不放宽决定/实际门禁不一致（含失实声明、陈旧建议、笔误）

- **证据**：
  - v4 §8.1（451-460 行）明确 Owner 2026-12-15 决定：10x 不放宽、不降档，
    生产档 2000/5000 calls 10x 是阶段 1 目标，阶段 1 只对同语义
    `proxy_media legacy`；但 `stage0-report.md`（`08:39` 未更新）35-41、
    147-155 行仍写“须 Owner 决策”，给出 “(a) 阶段 1 调整目标为接近
    6.3µs 可达目标 / ≤6.5–7µs 过渡验收”“(b) 阶段 2 normal ticking”
    “(c) 换 Linux/内核旁路”三选项；34、141-142 行仍称 “同机 1000 legs
    10x 物理上不可达”。
  - `stage0-linux-report.md` §5 表（211-222 行）仍列“不可达/几乎无余量，
    不可承诺”，尽管 230-241 行 Owner 段与 §7 已说不降档、naive floor
    不是物理墙；§6 标题重复为 `## 6. 复现命令## 6. 复现命令`（约 244 行）；
    §7 表含不存在的数据行/漏列 lossy 行（B4-05）。
  - `stage0-report.md:83-85` 声称 oracle 结构门禁含 seq gap/SSRC/payload
    纳入 `path_ok`/退出码——与代码相反（B4-01）；`stage0-linux-report.md`
    34 行称 24 次“有效测量”但含 pps -5% run（B4-02）；§7 275 行称 JSON
    记录 sendmmsg 调用/batch 比例（实际没有，B4-04）。
  - v4 文本笔误：56 行 `heartbeart`；483 行混入波斯语词 `另 گزارش`（应为 “另报告”）。
- **影响**：实现/QA/评审可能依据陈旧报告选择降档路径（违反 Owner 决定），
  或把未生效的门禁当作已关闭；文档追踪链断裂。
- **修复建议**：在两份 Stage0 报告顶部加“已被 v4 §8.1 / Owner 2026-12-15
  决定取代”声明，移除或明确标注历史选项 (a)/(c) 为未采纳，不得作为
  验收依据（保持 10x 目标、2000/5000 生产档、proxy_media 唯一主基线）；
  修正 24 次有效/pps 结论按 B4-02、修正 oracle 门禁描述按代码或先修代码
  （B4-01）、修正 lane_floor §7 表按 B4-04/05；修正重复标题与 v4 笔误；
  在 v4 附录给出 Owner 阈值签字模板（平台/负载/RTCP/主指标/重复/CI 规则）。

#### B4-09 [LOW] 范围/压力档残留：10ms ptime、1000 calls、RTCP-on Stage0 基线、mac/Linux 参考界限

- **证据**：v4 §2（79-80 行）首期 eligibility 仅允许 20ms（160B），其它
  ptime 需先冻结表并测试；v4 §8.1（461-465 行）负载矩阵只列 20ms
  PCMU/PCMA，未把 10ms ptime 压力档列入验收或明确列为阶段 2 延期项
  （此前 F4/G4 残余）；Linux 已有 100/500/2000/5000 calls 数据，1000 calls
  写“可按需补跑”；RTCP-off/on 双矩阵在 v4 §8.1（487-490 行）要求阶段 1
  执行，但 Stage0 无 RTCP-on 基线；macOS 仅参考但 `stage0-report.md`
  仍用 mac 数据给阶段 1 建议。
- **影响**：范围边界与压力/回归覆盖不完整，验收矩阵设计仍可能漏项。
- **修复建议**：在 v4 §8.1 增加明确矩阵表：必测主验收档 2000/5000 calls
  × RTCP-off/on × ≥5 次交替（20ms PCMU/PCMA、50pps/leg）；1000 calls 列为
  可选/回归；10ms ptime 明确列为阶段 1 范围外（或给出压力档与不降档的
  通过规则，待 Owner 确认）；macOS 数据明确只作参考、不参与 Linux 阈值
  冻结；补 RTCP-on 小规模 Stage0/阶段 1 基线后再冻结阈值。

### 4. 第四轮结论与 Verdict

**Verdict：ACCEPT WITH CHANGES（v4 设计方向已对齐 Owner 10x 不放宽不降档、
同语义 `proxy_media legacy` 唯一主基线、2000/5000 calls 生产档、规范与有效 run 约束及阶段 1 门禁清单；但当前可执行工具/数据/报告仍有关键缺口，
尤其是 oracle/退出码门禁与报告声明不符、生产档统计重复不足/无效 run 误标、
lane_floor 原型计数与可复现性缺陷、JSON schema/构建身份/失败证据未落地、
主指标分母实现未同步及历史报告与 Owner 决定冲突。上述问题在阶段 1 测量前
必须关闭，且 10x 目标保持不变、不接受降档/降口径。）**

关闭顺序建议（不改变 10x 目标，均按 v4 §8.3/§9 执行）：
1. **B4-01（HIGH）**：修复 `fs_stage0` oracle.ok/path_ok/退出码（含
   seq_gaps/SSRC/payload/ts 规则/peer errors/pps）并给 run 脚本加 schema/
   断言/失败即停/失败证据；同步修正报告失实声明；
2. **B4-02/B4-03（HIGH/MEDIUM）**：冻结可执行有效 run 规则并重跑/重标
   Stage0（2000/5000 calls ≥5 次 legacy/new 交错、记录完整噪声/pps/loss），
   淘汰单次与 pps -5%/lossy run 作为有效证据；
3. **B4-04/B4-05（HIGH/MEDIUM）**：修正并接入 `lane_floor`，补齐
   1000/4000/10000 legs 与 busy-poll/io_uring/AF_XDP 生产级 floor 评估，
   明确当前 naive floor 非物理墙、不得降档；
4. **B4-06/B4-07/B4-08（MEDIUM）**：同步主指标分母/窗口计数与 JSON
   schema v1/构建身份/失败证据，入库/登记工具与数据，消除报告与 Owner
   决定/代码的矛盾；
5. **B4-09（LOW）**：在验收矩阵中明确 10ms ptime/1000 calls/RTCP-on
   基线与 mac/Linux 参考界限。

完成 1–4 并取得 Owner 阈值签字后，进入阶段 1 编码/测量循环；现有 Stage0
与 lane_floor 数据仅可作初步诊断/方向校准，不得直接作为阶段 1 最终硬
验收阈值，也不得据此降低 10x 目标。

---

## 第四轮复核（v4.1）

复核对象：`docs/review/media-dataplane/redesign-v4.1.md`（338 行，
`2026-12-15 09:38`），并对照 `tools/media-plane-bench/`（`fs_stage0.c` 09:00、
`lane_floor.c` 09:21、构建/运行脚本、`lane-floor.jsonl` 11 条）、
`stage0-report.md` / `stage0-linux-report.md`（09:28 版本）、
`review-io-performance.md` 第四轮 IO4-05..08 与
`review-benchmark-robustness.md` 第四轮 B4-01..09。只读审查，未修改源码/
工具/报告。Owner 口径核对：v4.1 开头与 §7 保持 **10x 验收不放宽、不降档；
Linux 2000/5000 calls 为固定生产档目标**，未建议降档。

### 1. 逐项关闭状态

| 项 | v4.1 状态 | 证据与残余 |
|---|---|---|
| **B4-01 oracle/exit code/runner 门禁** | **部分关闭（契约基本补齐，细节仍有缺口）** | v4.1 §7（291-299 行）改用 Stage 1 新 harness 取代 `fs_stage0`，要求 `path_proof.ok && oracle.ok` 都进入退出码；`oracle.ok` 列 bad_version/bad_pt 白名单参数化/bad_len/bad_frame_len/bad_ccxp/source/seq_gaps/ssrc_changes/payload_mismatch/marker_mismatch/seq_map/ts_map/ssrc_map/pt_map；payload 逐包唯一；`peer_rx_forwarded_valid` 在 oracle 通过后计数；窗口/累计字段分离；JSON 输出 FS rx/tx/drop/peer tx/rx/RTCP；runner 动态端口、schema 校验、失败即停非零退出、保留证据、不覆盖。残余：`oracle.ok` 枚举未列出 `ts_jumps`（及 proxy/fast ts_jumps=0、normal ticking ts_jumps 冻结规则，见 B4.1-02）；`valid:false`/pps/loss/peer_tx_errors 失败是否都使 runner 非零未逐项绑定（B4.1-02）；当前 `fs_stage0.c` 旧缺陷仍在（v4.1 明说被新 harness 取代，但旧报告失实声明尚未修改，B4.1-03/06）。 |
| **B4-02 有效 run/重复/CI** | **部分关闭（要求已写，判定公式仍不严谨，证据未重标）** | v4.1 §7（300-309 行）要求 2000/5000 calls 各 ≥5 次 legacy/new 交错、RTCP-off/on 分开、median/min–max/IQR/95% CI（n≥5，IQR/median≤10% 否则加跑）；定义 `valid:false` 不进阈值/汇总；Stage0 历史单次/lossy 数据标 preliminary/acceptance:false；窗口 ≥4s measure + ≥2s warmup + ≥10s idle（缩短需 Owner 同意）。残余：loadavg/pps/lossless 阈值过宽或未定义实际量、CI 方法与 10x 通过判定公式缺失（B4.1-01）；现有历史数据/报告实际尚未标 preliminary/acceptance:false（B4.1-03）。 |
| **B4-03 有效 run 精确公式** | **部分关闭（有不等式，但阈值与边界算法需收紧）** | v4.1 §7（303-307 行）给出：`loadavg1_start <= max(2.0, 0.5*ncpu)`、`loadavg1_end <= max(2.0, 0.75*ncpu)`（自身负载计入需记录）、`abs(actual_pps-target)/target <= 1%`、`peer_tx_errors == 0`、lossless `|peer_tx - peer_rx_valid| / peer_tx <= 0.2%`（按 seq/窗口对齐，不用含 warmup backlog 累计值）、`lat_clipped==0` 或 diagnostic。残余见 B4.1-01：80 核下允许 start loadavg 40/end 60 过宽；自身 peer/session 负载如何记录/扣除未定义；`actual_pps` 的 tx/rx/offered 定义与 target 公式未冻结；0.2% 边界（500kpps 2s≈1M 包→2000 包≈4ms）的 seq/窗口对齐无算法；CI/加跑上限/10x 通过判定公式缺失。 |
| **B4-04 lane_floor 定位/工具修正** | **部分关闭（定位正确，工具修正要求仍不完整，实际文件未改）** | v4.1 §7（310-318 行）正确将当前 `lane_floor` 标注为 simplified syscall reference、非 production floor；要求工具输出 `tx_errors`、sendmmsg partial/错误、lane 测量窗口计数快照（events/polls/rmm/bgt 与 tx/rx 同边界）、`lat_clipped` 与字段名 `p50_lower_bound_bucket_us`/`p99...`，不再把含 backlog 行标 lossless；Stage 1 新 production-like floor 必测 1000/4000/10000 sockets、lanes 1/2/4/8、batch=1/条件 burst/显式 16、RTCP-off/on、epoll/kqueue（或 Linux epoll）+ busy-poll + io_uring multishot/AF_XDP 原型，记录 per-pkt/批直方图/syscall 分类/lane 负载/drop/EAGAIN/精确 p99；不因 floor 高低改 10x 口径。残余：未明确要求修复 lane_floor 的源地址/family sockaddr 校验、RTP version/CC/X/P/PT/帧长校验、2048B 池/路由/控制命令/deadline/统计快照/RTCP、跨腿 socket 发送拓扑（当前同 fd hairpin 源端口不是 partner leg socket）；未明确 floor 测量窗口 warmup drain/seq 边界、rx 侧错误/drop、`valid_run`/失败原因输出；实际 `lane_floor.c`/`lane-floor.jsonl` 未按此修改、未接入 `build_stage0.sh`/`run_linux_stage0.sh`（B4.1-03、B4.1-04）。 |
| **B4-05 lane_floor 数据/报告一致性** | **部分关闭（原则已写，报告表未修）** | v4.1 §7（310-323 行）要求不再把含 backlog 行标 lossless、字段名区分下界、历史报告旧章节标被取代、修正重复标题/交叉引用/命名/Stage0 mac 数据早于源码说明；但未点名清理 `stage0-linux-report.md` §7 表中不存在于 `lane-floor.jsonl` 的“前期数据”行、漏列的 lossy 行、仍称“生产级 floor”的标题、raw 530kpps 行与报告 “500k” 的不一致、latency 桶下界语义表头；报告与 JSONL 实际仍未更新（B4.1-03）。 |
| **B4-06 主指标分母** | **已关闭（设计层）** | v4.1 §7（295-298 行）明确 `peer_rx_forwarded_valid` 在 oracle 校验通过后才计数为主指标 `cpu_us_per_peer_forwarded_pkt` 的分母；窗口/累计字段分离；JSON 输出 `fs rx valid`/tx attempt/success/drop/peer tx/rx/各层 drops/RTCP 包；`processed` 不混作判据（沿用 v4 §8.1）。仍待 Stage1 新 harness 实现与 schema/报告落地（归 B4.1-03/05）。 |
| **B4-07 JSON schema/构建身份/失败证据** | **部分关闭（契约引用 v4 §8.3，具体 schema/实现未冻结）** | v4.1 §7（319-323 行）要求 JSON schema v1 字段落地：commit、binary/lib sha256、CFLAGS、config snapshot、host/kernel/CPU/loadavg start/end、valid/失败原因、syscall/RSS/latency/RTCP；但未定义具体 schema 文件/校验器、per-leg RSS 峰值/稳态、p50/p99/p999 精确测量点、syscall 分类字段、host 频率/affinity、runner 构建自身 hash、失败证据目录结构与退出码；当前 Stage0 JSON/env 未变（mac env 无 lib sha/CFLAGS；Linux env 无 harness/sha；`tools/media-plane-bench/` 与 `docs/review/media-dataplane/` 在 git 中仍 `??` 未跟踪）。 |
| **B4-08 文档一致性/Owner 决定** | **部分关闭（v4.1 规定要标历史章节被取代，实际报告未改且新增交叉引用错）** | v4.1 §7（321-323 行）要求历史报告“待 Owner/降档/不可达”章节标“Owner 决策前观察，已被 v4/v4.1 §8 取代”；但实际 `stage0-report.md` 仍保留待 Owner 决策与 (a) 6.5–7µs/降档选项（35-41、151-158 行），`stage0-linux-report.md` 仍有 `## 6. 复现命令## 6. 复现命令` 重复标题（242 行）、§1 “24 次有效测量”（34 行，含 -5% pps run）、§5 “不可达/不可承诺”表（203-223 行）；v4.1 自身第 322 行引用 “v4/v4.1 §8” 错误——v4.1 的 Stage1 harness 门禁在 §7，§8 是执行顺序；§7 第 291 行把 B4-05（lane_floor 报告一致性问题）与 harness/门禁并列，标签与第四轮 B4-xx 映射不一致（B4.1-06）。 |
| **B4-09 范围/压力档** | **已关闭（设计层）** | v4.1 §7（324-326 行）验收矩阵冻结：主档 Linux 2000/5000 calls（4000/10000 legs，50pps/leg，20ms PCMU/PCMA，RTCP-off/on，5+ reps），macOS 仅参考；1000 calls/10ms ptime 作为 stress/diagnostic 记录但非主通过条件；RTCP-on 基线 Stage1 落地。保持 Owner 10x 目标。 |
| **IO4-05 lane_floor 测量窗口/计数错位** | **部分关闭（契约已列，实际工具未修且缺细节）** | v4.1 §7（311-313 行）要求 events/polls/rmm/bgt 与 tx/rx 同测量边界快照、输出 `tx_errors`、sendmmsg partial/错误、不再把含 backlog 行标 lossless；但未明确 warmup 结束 stop_tx/drain/seq 边界算法、FS 侧 RX EAGAIN/错误/drop 计数、`valid_run`/失败原因字段；当前 `lane_floor.c` 仍是 join 后汇总（含 warmup），`tx_errors` 未打印、无 sendmmsg 调用/部分发送计数、旧字段名（B4.1-03/04）。 |
| **IO4-06 latency 幂次桶下界/裁剪** | **大部分关闭（要求正确，需工具落地）** | v4.1 §7（313 行）要求输出 `lat_clipped`、改字段名为 `p50_lower_bound_bucket_us`/`p99...`，Stage1 production floor 要求精确 p99；需补充：>1s 样本不应静默丢弃，应保留 overflow 桶/计数与 max/均值，或明确 `lat_clipped_over_1s` 不进 p50/p99 时的口径；实际 `lane_floor.c` 仍只记录 <1s 且无 clipped 字段，报告 §7 仍列 bucket 数值未标下界/裁剪（B4.1-03）。 |
| **IO4-07 Stage0 Linux 报告对齐/可追溯** | **部分关闭（要求标记历史章节，实际表未清理）** | v4.1 §7（319-323 行）要求历史报告旧章节标注被 v4/v4.1 §8 取代、修正重复标题/命名/Stage0 mac 数据早于源码；但未明确要求逐行机器生成/保留 `source_json`、删除不可追溯“前期数据”行、补 lossy 行、标注有效 run/latency 下界，实际报告仍存在上述问题（B4.1-03/06）。 |
| **IO4-08 production-like floor 覆盖/模型** | **大部分关闭（矩阵已定，模型修正未完全列出，数据尚缺）** | v4.1 §7（314-318 行）补齐 1000/4000/10000 sockets、lanes 1/2/4/8、batch=1/条件 burst/显式16、RTCP-off/on、epoll/kqueue 或 Linux epoll、busy-poll、io_uring multishot/AF_XDP 原型、批大小直方图/syscall 分类/lane 负载/drop/EAGAIN/精确 p99，并声明 floor 不改 10x；残余：floor 模型未明确加入源地址/端口与 family 校验、RTP version/CC/X/P/PT/帧长校验、固定 2048B 池/路由/控制命令/统计快照/deadline/RTCP fd、cross-leg socket 发送拓扑（当前同 fd hairpin）；也没有要求先删除/重跑现有 11 条旧 lane-floor 数据、按 5+ 有效 run 汇总（B4.1-04、B4.1-03）。 |

### 2. 残余阻断项（B4.1-xx）

#### B4.1-01 [HIGH] 有效 run 精确公式/CI/10x 判定仍不足以冻结阶段 1 验收

- **证据**：v4.1 §7 第 303-307 行：
  - `loadavg1_start <= max(2.0, 0.5*ncpu)`、`loadavg1_end <= max(2.0, 0.75*ncpu)`：
    在 80 核 Linux 允许 start=40、end=60（最高约 50%/75% 核处于可运行状态），
    `max(2, ...)` 只标注“自身负载计入需记录”，未定义如何记录/区分自身
    session/peer worker 与外部噪声，也未记录测量窗口最大负载/频率/可用 CPU；
    相比第四轮 B4-03 关注的 80 核验证环境（loadavg 约 9–20），该门槛可能
    放行明显噪声 run。
  - `abs(actual_pps - target)/target <= 1%` 未定义 `actual_pps` 是
    `peer_tx_delta / measure_wall` 还是 `peer_rx`/offered，`target` 取
    `legs*pps` 还是 `calls*2*pps`（按 4000 legs*50=200k、10000*50=500k 应为
    后者，但公式未写）；窗口边界/ drain 后的定义未写。
  - lossless `|peer_tx - peer_rx_valid| / peer_tx <= 0.2%` 在 500kpps×2s=1M
    包时允许 2000 包≈4ms 边界差；“边界按 seq/窗口对齐，不用含 warmup
    backlog 的累计值”只是原则，未定义逐包 seq 账本/窗口起止 drain 的算法
    （当前 `rx>tx` 行如 4000 mmsg lanes=2 rx 401825 vs tx 400103、10000
    epoll lanes=4 rx 1060549 vs tx 999874 仍会落入/绕过 0.2%）。
  - 报告只要求 median/min–max/IQR/95% CI（n≥5，IQR/median≤10% 否则加跑），
    未冻结 95% CI 计算方法（t/bootstrap/median CI 等）、最多加跑次数与
    停止规则、离群值剔除，以及**legacy/new 比较的 10x 通过判定公式**
    （例如 new 的保守统计量 ≤ legacy 保守统计量/10）；没有该公式时
    “≥10x”在 CI 下仍可被不同解释。
- **影响**：在阈值冻结/阶段 1 验收时仍可能出现“噪声 run 被判有效”或
  “CI 重叠时是否通过”争议；与 Owner 要求的 10x 不放宽目标不符（放宽
  noise 门槛也等于降低测量有效性）。
- **修复建议**：冻结精确公式：记录测量窗口 `loadavg_max/mean` 与自身负载
  基线（建议同时给总 loadavg 与扣除自身 worker 后的外部可运行数/CPU idle
  比例，门槛按有效可用核而非仅总 loadavg，并明确 start/end 上限收紧到不
  掩盖噪声）；定义 `actual_pps = peer_tx_delta / wall_measure`、
  `target = legs*pps`，规定 warmup 后 drain 与测量窗口 seq 区间边界；
  lossless 用逐 seq 账本（窗口内发出且收到/超时未收到）而非累计差；
  CI 明确用 t 或 bootstrap 公式、加跑上限/停止规则与 10x 通过判定公式
  （固定 10x 目标，不放宽）；`lat_clipped` 口径与 >1s overflow 计数单列。

#### B4.1-02 [HIGH] Stage1 oracle 门禁仍漏 `ts_jumps`/mode 规则，runner 失败即停/退出码未逐项绑定

- **证据**：v4.1 §7（291-299 行）`oracle.ok` 字段枚举包含 seq_gaps/
  ssrc_changes/payload_mismatch/marker/seq_map/ts_map/...，但**未列出
  `ts_jumps`**，也未写第四轮 B4-01/B4-05 要求的 mode-aware 规则（proxy/fast
  `ts_jumps==0` 结构门禁；normal ticking ts_jumps 单独冻结/阶段2 trace 归因）；
  `ts_map` 不等价于 `ts_jumps` 计数门禁。runner 段（298 行）写“JSON schema
  校验、失败即停非零退出”，但未说明 `valid:false`（pps/loadavg/loss/
  `peer_tx_errors`）与 `oracle.ok=false`/`path_proof.ok=false` 是否全部
  非零、失败 run 是否保留独立目录并终止矩阵、schema 校验失败是否重试；
  也未明确 v4 §8.3 差分 oracle（legacy vs new 同输入逐包比较）和 negative/
  失败注入矩阵（sendto EAGAIN/ENOBUFS、畸形/CC/X/P/PT/帧长、AUTOADJ/
  telephone-event/CN negative eligibility、RTCP 队列溢出、lane fault 等）
  继续作为 Stage1 harness 门禁清单（v4 仍有效，但 v4.1 未重申入 §7）。
- **影响**：Stage1 harness 仍可能漏掉 ts_jumps（尤其正常 ticking 与 proxy
  混淆）或把 invalid run 当作 skipped/继续，造成 oracle/退出码门禁再次
  松散；差分 oracle/负向用例若未列明，实现阶段可能只做自我校验。
- **修复建议**：在 §7 `oracle.ok` 显式加入 `ts_jumps` 及 mode 规则
  （Stage1 proxy/fast 结构门禁 `ts_jumps==0`；normal ticking 用显式
  allow/字段，不得忽略），negative/注入用例仅允许显式 allowed 字段；
  在 runner 契约逐项列出失败即停条件（schema 失败、path/oracle 失败、
  `valid:false`、pps 偏差 >1%、loss 超阈、peer_tx_errors>0、loadavg 超阈、
  clipped/drop inject 非预期）及非零退出码与失败证据目录；引用/重列
  v4 §8.3 差分 oracle 与 negative 矩阵作为 Stage1 exit gate。

#### B4.1-03 [MEDIUM] 现有工具/报告/数据尚未执行 v4.1 要求，旧失实声明与旧数据仍可直接误用

- **证据**：v4.1 §7 要求“修正旧报告失实声明”“Stage0 历史单次/lossy 数据
  全部标 preliminary/acceptance:false”“历史报告旧章节标被取代”和
  `lane_floor` 工具字段/逻辑修正，但工作树中：
  - `tools/media-plane-bench/lane_floor.c` 仍为 09:21 原版（171 行
    `if (s == n) la->tx++; else la->tx++;`、`tx_errors` 未打印、无
    sendmmsg_calls、无 `lat_clipped`、仍 `p50_bucket_us/p99_bucket_us`）；
    `lane-floor.jsonl` 仍为 11 条旧数据，`build_stage0.sh`/`run_linux_stage0.sh`
    仍不构建/运行 lane_floor；
  - `stage0-report.md` 仍有待 Owner 决策/降档选项（35-41、151-158 行）；
    `stage0-linux-report.md` 仍有重复标题（242 行）、34 行“24 次有效测量”、
    §5 “不可达/不可承诺”表（203-223 行）、§7 “生产级 floor”标题及不可追溯
    “前期数据”行（286 行）、漏列 lossy 行，且无 `preliminary/acceptance:false`
    标记；`stage0-report.md:83` 失实 oracle 门禁声明仍在；`lane-floor.jsonl`
    无 valid/loss 字段；
  - `tools/media-plane-bench/` 与 `docs/review/media-dataplane/` 在 git 中
    仍为 `??` 未跟踪；mac `fs_stage0` 二进制仍早于源码（08:35 vs 09:00），
    无二进制 hash 对应证明。
- **影响**：阶段 1 启动前若直接引用旧报告/旧 JSON/lane-floor 表，仍会
  把 5000 notick pps -5%、lossy floor、单次数据或不可追溯行当有效证据，
  或读到过时降档建议；工具/数据未入库使复现链不成立。
- **修复建议**：按 v4.1 §7 先完成报告与工具修订再进入 Stage1 harness
  改造（v4.1 §8 step2）：更新 `lane_floor.c` 并重跑/重存数据、接入构建/
  运行脚本；在两份 Stage0 报告加“Owner 决策前观察/已被 v4/v4.1 §7 取代”
  与 `preliminary/acceptance:false` 标记，按有效 run 规则重标/重算；
  删除或补回不可追溯行、列出全部 lossy/invalid 行并标注；修正重复标题、
  失实门禁声明与过时阈值建议；登记/提交工具与数据清单及二进制/库 hash，
  并用当前源码重建 mac 数据。

#### B4.1-04 [MEDIUM] lane_floor 模型的 production-like 修正项未在 v4.1 §7 明确列全

- **证据**：v4.1 §7（310-318 行）已修正定位（simplified syscall reference）、
  计数同边界、tx_errors/sendmmsg partial/lat_clipped/字段名和 production-like
  矩阵（含 1000/4000/10000、lanes、batch、RTCP-off/on、busy-poll、
  io_uring/AF_XDP、精确 p99），但相对 IO4-05/06/08 与第四轮 B4-04 仍缺：
  1) 源地址/端口与 family sockaddr 校验、version/CC/X/P/PT/帧长校验、
     固定 2048B 池、per-leg 路由、控制命令/deadline、stats 快照、RTCP fd
     登记等模型要求未写入 floor 工具/Stage1 floor 契约（v4 §8.2 有部分
     设计但未在本补丁明确 floor 模型需具备）；
  2) 当前 `lane_floor` 从 `fs_fd[gi]` 收到后用同一 fd 发往 partner peer，
     而不是真实 pair relay 经 partner leg socket（源端口/alias 语义不同），
     v4.1 未指出需修正/说明该简化偏差；
  3) floor 测量窗口的 warmup drain/seq 边界、FS 侧 RX EAGAIN/错误/drop、
     `valid_run`/失败原因字段、延时 >1s overflow 计数（未静默裁剪）未写入；
  4) 现有 11 条旧数据未标 invalid/未重跑，也未要求按 5+ 有效 run 汇总。
- **影响**：即使按 v4.1 补了字段和矩阵，简化模型的源/协议校验与发送
  拓扑偏差仍可能低估真实 lane 成本；延迟裁剪与旧数据未标记会继续误导
  10x 可行性判断。
- **修复建议**：在 §7 floor 契约补充模型必需项（pair 跨腿 socket 源端口、
  源/协议合法性校验、池/路由/控制/RTCP/deadline 与统计快照）；明确规定
  测量窗口 stop_tx/drain/seq 账本、rx 错误/EAGAIN/drop、valid_run 与
  latency overflow/clipped 字段不静默丢弃；将旧 lane-floor 数据标
  simplified/invalid/历史并重跑，floor 只作优化参考不改变 10x 目标。

#### B4.1-05 [MEDIUM] JSON schema v1/构建身份/失败证据的具体契约仍需冻结并落地

- **证据**：v4.1 §7（319-323 行）列出 schema v1 的字段名称范围并引用
  构建身份，但未给出可执行 schema 文件/校验器/必填字段类型与退出码；
  `fs_stage0.c` JSON（929-989 行）仍未含 schema_version/commit/binary/lib
  sha256/CFLAGS/config snapshot/valid/失败原因/分层 drop/RTCP/syscall/
  p50-p99-p999/per-leg RSS；`stage0-data/env.txt`（mac）无 lib sha/CFLAGS，
  Linux env 仅 lib sha 无 harness hash；`tools/media-plane-bench/` 未跟踪。
- **影响**：阶段 1 harness 仍可能以口头字段列表实现出互不兼容 JSON，
  无法验证二进制/编译身份、无法审计失败 run；B4-07 与 B4-06 的实现闭环
  缺一份冻结 schema。
- **修复建议**：在 v4.1 或 Stage1 harness 前置文档中冻结 JSON schema v1
  （JSON Schema 文件 + 必填/类型/单位/窗口或累计标记/`valid`/
  `invalid_reasons`/`acceptance` 字段），明确 commit、harness 自身与
  libfreeswitch 的 sha256、CFLAGS/config snapshot、host/kernel/CPU 频率/
  affinity/loadavg、per-leg RSS 峰值/稳态、精确 p50/p99/p999 测量点、
  syscall 分类、RTCP-off/on、sender CPU/errors、分层 drop 与失败证据目录；
  runner 校验 schema 并保留失败证据；工具/数据入库或登记 manifest。

#### B4.1-06 [LOW] v4.1 交叉引用与 B4 标签小不一致

- **证据**：v4.1 第 322 行称历史章节“已被 v4/v4.1 §8 取代”，但 v4.1 的
  Stage1 harness/oracle 门禁在 **§7**，§8 是“更新后的阶段 1 启动执行
  顺序”；第 291 行写“**B4-01/B4-05/B4-06**”对应 Stage1 harness，而按
  第四轮 `review-benchmark-robustness.md` 编号 B4-05 是 lane_floor 数据/
  报告一致性（非 harness）、B4-06 是主指标分母；标题称收敛 HIGH/MEDIUM
  但同节也纳入 B4-09（LOW）。另 v4.1 §7 要求修正的重复标题/拼写
  （`stage0-linux-report.md:242`）与 v4 中旧波斯语词等需在实际文件同步
  （v4.1 行 322 仅写为要求）。
- **影响**：评审/实现按交叉引用查找门禁时可能落错章节或漏掉 lane_floor
  一致性问题；文档收敛不彻底会削弱可追溯性。
- **修复建议**：将 322 行改为 v4 §8.1/§8.3 与 v4.1 §7（或明确统一引用），
  第 291 行标签改为实际覆盖项（B4-01/B4-06 等）并对 B4-05 单独落实
  lane-floor 报告清理；修正实际报告重复标题/旧章节/拼写与不可追溯表行
  （与 B4.1-03 一起执行）。

### 3. 结论与 Verdict

**Verdict：ACCEPT WITH CHANGES（v4.1 在契约层显著收紧了第四轮残余：
B4-06 主指标分母、B4-09 范围矩阵已关闭；B4-01/02/03/04/05/07/08 与
IO4-05..08 的方向/原则已正确写入，lane_floor 已明确降格为 simplified
syscall reference、production-like floor 矩阵与 lat_clipped/同边界/字段
改名要求已补，Owner “10x 验收不放宽、不降档；Linux 2000/5000 calls 固定
目标”保持。但仍需在进入阶段 1 harness 改造/测量前关闭下列阻断项：
B4.1-01（有效 run 阈值过宽、自身负载/actual_pps/lossless seq 边界/CI
方法/10x 通过公式未冻结）、B4.1-02（oracle 漏 ts_jumps/mode 规则与
runner 失败即停/退出码逐项绑定）、B4.1-03（当前工具/报告/数据未执行
v4.1 修正，仍有旧失实声明、不可追溯行与未修改 lane_floor）、B4.1-04
（floor 模型源/协议/拓扑/window 细节未列全）、B4.1-05（schema v1/构建
身份/失败证据未冻结落地）；B4.1-06 文档交叉引用与标签清理。）

上述阻断项关闭后，按 v4.1 §8 顺序进行 Stage1 harness/oracle 改造与
复跑基线；**10x 目标不放宽、不降档，2000/5000 calls 生产档与同语义
proxy_media legacy 基线不变；不因当前 naive lane_floor 数据调整阈值**。

---

## 第四轮复核（v4.2）

复核对象：`docs/review/media-dataplane/redesign-v4.2.md`（264 行，
`2026-12-15 09:42`），并核查工作树中 `tools/media-plane-bench/`
（`fs_stage0.c` / `lane_floor.c` 09:42 更新）与两份 Stage0 报告
（09:28 版本）。只读审查，未改其他文件。Owner 口径核对：v4.2 第 4、6 行
与 §5/§6 保持 **10x 不放宽、不降档；Linux 2000/5000 calls 生产档 10x
为固定目标**，无需改口令；本轮只检查 B4.1-01..06 等 HIGH/MEDIUM 项是否
关闭及是否引入新 HIGH/MEDIUM。

### 1. B4.1-01..06 及 IO4 对应项状态

| 项 | v4.2 状态 | 证据与残余 |
|---|---|---|
| **B4.1-01 有效 run 精确公式/5+重复/CI** | **已关闭（契约）** | v4.2 §5（203-219 行）：loadavg 收紧为 `start <= max(2,0.25*nCPU)`、`end <= max(2,0.35*nCPU)`（自身负载计入并记录）；`target_pps=legs*pps_per_leg`；measure 去首尾 10ms 边界，`actual_pps=peer_tx_in_trimmed_window/trimmed_wall`、偏差 ≤1%；主指标分母 `peer_rx_forwarded_valid` 定义为窗口内按每 leg seq/time 匹配且 oracle 校验通过的包；lossless `|peer_tx_window-peer_rx_valid|/peer_tx_window <=0.2%`（按 seq/time 区间，不用 warmup 累计）；`peer_tx_errors==0`、schema/path/oracle 全通过、`lat_clipped==0`（否则 diagnostic）；失败 `valid:false + invalid_reasons[]`、runner 非零退出；主验收档 legacy/new 交错 5 轮，median/min/max/IQR、95% CI = mean ± t_{0.975,n-1}·s/√n（n=5..9 表），IQR/median>10% 加跑至 n=9 仍超则整组 invalid 换主机；10x 通过公式 `median_baseline/median_new >= 10.0` 且双方 valid、同配置同分母。仅 LOW 备注：CI 用 mean 而通过判定用 median，报告需同时给 mean/median；`loadavg1_end<=0.35*nCPU` 计入自身负载时对 5000-call legacy（CPU 34–40 cores/80）需在 Stage1 实测确认不会误拒合法 run（当前窗口下预计通过，不构成设计阻断）。 |
| **B4.1-02 oracle/runner 门禁与退出码** | **已关闭（契约，且 `fs_stage0.c` 已先修）** | v4.2 §5（220-231 行）：`oracle.ok` 明确含 `ts_jumps`（mode-aware：阶段 1 proxy/fast 必须 0；normal ticking 仅参考、阶段 2 前完成 trace 归因冻结），并含 bad_version/bad_pt 白名单参数化/bad_len/bad_frame_len/bad_ccxp/source/short/oversize/seq_gaps/ssrc_changes/payload_mismatch/marker_mismatch/seq_map/ts_map/ssrc_map/pt_map/duplicate/out_of_order；negative/注入仅按预期 allowed 字段逐项断言；runner 退出码 0 仅当 schema 通过 && valid=true && path_proof.ok && oracle.ok && pps 偏差≤1% && loss≤0.2% && peer_tx_errors==0 && lat_clipped==0 && binary/lib sha256 与配置 hash 匹配，否则非零并保留失败证据；重申 v4 §8.3 差分 oracle 与 negative 矩阵。工作树 `fs_stage0.c`（09:42）已补 `oracle_ok` 含 seq_gaps/ssrc/payload/ts_jumps（proxy 或 !ticking 要求 ts_jumps==0）、`tx_err_final` 与 path_ok 联动、oracle.ok 输出同源。 |
| **B4.1-03 工具/报告/数据执行状态** | **契约已关闭；执行待 §6 step1 落地（非新阻断）** | v4.2 §5（242-252 行）已列明立即/Stage1 前置修正：`lane_floor.c` simplified reference、tx 成功/失败、tx_errors、sendmmsg partial 逐条、测量边界快照（events/polls/rmm/bgt 与 tx/rx 同窗口）、`lat_clipped_over_1s`/`p50_lower_bound_bucket_us`/报告“≥”；旧 JSONL 重跑或标 legacy；两份报告清理重复标题/“24 次有效”/不可达不可承诺章节标“Owner 决策前观察，已被取代”/删不可追溯行/proxy 命名/`preliminary/acceptance:false`。工作树现仅部分更新：`fs_stage0.c` 已修 oracle 门禁；`lane_floor.c` 已加 tx_err/sendmmsg_calls/partial/lat_clipped/字段更名，但 `events/polls/rmm/bgt` 仍为 join 后累计（仅改名为 `*_cumulative`，尚未实现与测量窗口同边界快照），`lane-floor.jsonl` 未重跑（仍 11 条旧字段），两份报告仍保留 09:28 旧文本（重复标题、24 次有效、旧章节、无 preliminary 标记），`schema/stage1-run.schema.json` 尚未创建。以上均已写入 v4.2 §5 + §6 step1“进入阶段 1 代码先落 harness/oracle/schema/runner 门禁与 lane_floor 修正”，按要求须在 Stage1 编码/测量前完成并复验；不构成 v4.2 文档的新 HIGH/MEDIUM 设计阻断，但执行验收时必须逐项核对。 |
| **B4.1-04 floor/harness 模型** | **已关闭（契约）** | v4.2 §5（232-241 行）production-like floor 必需源地址/端口/family 校验、RTP version/CC/X/P/PT/帧长校验、固定包池/路由/控制命令/deadline/RTCP fd 与快照、跨腿 alias fd 发送拓扑（不跨 fd sendmmsg）、warmup drain/seq 窗口边界、rx 错误/drop/EAGAIN、valid_run/lat_clipped；矩阵 1000/4000/10000 sockets × lanes 1/2/4/8 × batch 1/显式16 × RTCP-off/on × epoll/kqueue + busy-poll + io_uring multishot/AF_XDP 原型；输出精确 p50/p99/p999（或明确 HDR 误差）、syscall 分类、批大小直方图、lane 负载、per-leg RSS、schema v1/校验器、构建身份（commit/binary/lib/CFLAGS/config/harness sha256）；历史单次/lossy 标 `preliminary:true, acceptance:false`。仅 LOW 澄清：line 234 “leg i 的 fd 发往 partner peer”需明确指**收包腿的包经 partner 腿 alias fd（源端口=partner 本地端口）发往 partner peer**；若沿用当前同 fd hairpin 源端口，应显式标为简化偏差，避免与源端口校验/真实 pair socket 拓扑矛盾。 |
| **B4.1-05 JSON schema v1/构建身份/失败证据** | **已关闭（契约，文件待 §6 step1 提交）** | v4.2 §5（249-252 行）冻结路径 `tools/media-plane-bench/schema/stage1-run.schema.json` 与校验器（Stage1 harness 落地时同步提交），必填字段含 per-leg RSS、精确 p50/p99/p999、syscall 分类（recv/send/epoll/kevent/io_uring）、harness/binary/lib sha256、CFLAGS/config snapshot、loadavg start/end、valid/reasons、acceptance/preliminary；runner 非零/失败证据规则见 B4.1-02。当前 schema 文件尚未创建、实际 JSON/env 未更新，属 §6 step1 执行前置；无新增设计阻断。 |
| **B4.1-06 文档一致性/交叉引用** | **已关闭（要求；LOW 文档笔误待同步）** | v4.2 §5（245-248 行）要求修正历史报告重复标题、24 次有效、不可达/不可承诺章节标 Owner 决策前观察已被取代、删不可追溯行、proxy 命名统一、preliminary 标记，以及 v4.1 §7 引用、B4-01/05/06 标签、标题包含 B4-09；但报告中这些修改实际尚未执行（归 B4.1-03 执行前置）。v4.2 自身有 LOW 交叉引用误写：线 228 写“§7 重申 v4 §8.3…”而 v4.2 仅 §1..§6；线 246 写“已被 v4/v4.1/v4.2 §7/§8 取代”应为 v4 §8.1/§8.3、v4.1 §7、v4.2 §5。LOW，建议同步修正。 |
| **IO4-05/06/07/08 对应** | **已关闭（契约）** | IO4-05 计数同边界/tx_errors/sendmmsg partial/不把 backlog 标 lossless → §5 242-244（同边界快照仍需 lane_floor 实际实现）；IO4-06 lat_clipped/字段下界命名/精确 p99 → §5 238、244；IO4-07 报告对齐/不可追溯行清理 → §5 245-248（待执行）；IO4-08 production-like 矩阵/模型/busy-poll/io_uring/AF_XDP/精确 p99 → §5 232-241。 |

### 2. 残余项与新增问题检查

- **无 HIGH/MEDIUM 阻断项**（B4.1-01..06 与 IO4-05..08 在 v4.2 契约层均已关闭；
  未发现 v4.2 引入新的 HIGH/MEDIUM 设计矛盾）。
- **LOW 建议项（不阻断 ACCEPT）**：
  1. **B4.2-L1 文档交叉引用**：v4.2 仅 §1..§6，230-231 行“§7 重申 v4 §8.3”
     和 246 行“v4/v4.1/v4.2 §7/§8”应为 v4 §8.1/§8.3、v4.1 §7、v4.2 §5。
  2. **B4.2-L2 floor 拓扑措辞**：line 234 明确 partner 腿 socket 发送（源端口
     =partner 本地 RTP 端口）与 peer 侧源校验，避免被实现成同 fd hairpin；
     若刻意保留 hairpin 模型，须在 floor 报告标为偏差/乐观简化。
  3. **B4.2-L3 统计公式小注**：95% CI 用 mean±t·s/√n 而 10x 通过判定用 median，
     报告需同时输出 mean 与 median（并确保 IQR/median 与 n=5..9 表一致）；
     `loadavg1_end<=0.35*nCPU` 含自身 legacy 负载，Stage1 需在 80 核上确认
     不会误拒 5000-call legacy 基线（预计通过，实测验证即可）。
  4. **B4.2-L4 执行前置核对**：工作树当前仅 `fs_stage0.c` oracle 门禁和
     `lane_floor.c` 部分字段修正已落；`lane_floor` 的 events/polls/rmm/bgt 同窗口
     快照、旧 JSONL 重跑/标记、两份报告清理、`schema/stage1-run.schema.json`
     与校验器仍须按 v4.2 §5/§6 step1 在 Stage1 编码/测量前完成并复验。

### 3. 结论与 Verdict

**Verdict：ACCEPT（v4.2 已关闭 B4.1-01..06 / IO4 对应的 HIGH/MEDIUM 契约
阻断项：有效 run 公式/5+交错/CI/10x 判定、oracle 全字段与 ts_jumps mode 规则、
runner 退出码/失败证据、floor production-like 模型与矩阵、schema v1/构建身份、
文档修正要求均已冻结；无新增 HIGH/MEDIUM 阻断。Owner 口径保持 10x 不放宽
不降档、Linux 2000/5000 calls 固定生产目标。仅存在上述 LOW 文档/表述修正项，
以及须按 §6 step1 在 Stage1 编码测量前执行的工具/报告/schema 落地与复验项。）**
