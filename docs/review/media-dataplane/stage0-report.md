# 阶段 0 报告：production-faithful 媒体面基线、路径证明与 oracle 骨架

> **历史观察标注（Owner 决策前）**：本报告中的 macOS 单次/naive-floor 校准与
> “不可达/待 Owner 决策”结论是 2026-12-15 Owner 固定 10x（不放宽不降档；
> Linux 2000/5000 calls 生产档为目标）及 v4.2/v4.3 之前的初步观察；naive
> epoll-relay floor 不是物理墙。当前有效契约见 `redesign-v4.3.md`，多 lane
> floor 与生产级优化见 `stage0-linux-report.md` §7 与 `stage0-data-linux/`。

日期：2026-12-15。代码基线：`831329c032`。未修改核心媒体代码，未 push。
原始数据：`docs/review/media-dataplane/stage0-data/`（2026-12-15 刷新，JSON 含每 run
`loadavg1_start/end`、`fs_maxrss_kb`、`peer_cpu_s`、`path_proof`、`oracle`）。

## 1. 结论摘要

1. 已把旧 standalone 模型替换为 production-faithful harness：真实
   `libfreeswitch`、真实 `switch_core_session_t`、真实 `switch_core_media`/`switch_rtp_t`、
   真实 `switch_ivr_multi_threaded_bridge()`、真实 UDP peer（独立子进程发送/接收，
   CPU 不计入被测进程），并对路径做了运行时断言。
2. 真实旧路径每包 CPU 远高于旧 standalone 模型的 12.8 µs：500 calls / 1000 legs /
   50 pps/leg（JSON 中“500-call”）下：
   - normal bridge + ticking：**74.66 µs/rx-pkt**，3.73 cores（0.373% core/leg），
     idle **4.66 cores**；
   - normal bridge + notimer：**56.64 µs/rx-pkt**，2.83 cores（0.284% core/leg），
     idle 0.0016 cores；
   - proxy_media：**54.45 µs/rx-pkt**，2.72 cores（0.272% core/leg），
     idle 0.0015 cores。
   （同时报告 processed-pkt 口径：rx+tx 双方向各计一次时分别为 37.35/28.33/27.22 µs。）
3. 同机平台下界（`net_floor`，单线程紧循环、独立 sender 进程，3 次）：
   - 仅 `recv()`：**2.63 µs/pkt**（2.54–2.65）；
   - `recv()+sendto()` 直接 relay：**6.29 µs/pkt**（6.17–6.41）。
   注意：relay 发送端无节流，100k 目标只收到约 80k（约 20% 丢包未节流），且不含
   kqueue/epoll、多 fd 调度、RTP 路由/头改写；因此 6.29 µs 是**乐观的单线程经验下界**，
   不是 event-loop 生产下界。
4. 10x 校准（本机 Apple M4 10-core / Darwin 27.2）：
   - 相对 production 默认 `normal ticking`：500 calls 目标 **7.47 µs/rx-pkt**
     （100 calls 中位 7.78 µs），约为经验 floor 的 1.2×；理论上界约 11.9×–12.4×，
     但未计 event-loop/poll/多 fd/头改写，仍属紧目标。
   - 相对 `normal notimer`：500 calls 目标 **5.66 µs/rx-pkt**；相对 `proxy_media`：
     目标 **5.45 µs/rx-pkt**；两者均**低于** 6.29 µs 经验 floor（即使该 floor 偏乐观），
     同机 1000 legs 下 10x **物理上不可达**（乐观上界约 8.7–9.0×）。
   - **首期范围与基线匹配问题（须 Owner 决策）**：阶段 1 只替换 `CF_PROXY_MEDIA`，
     与它语义对应的是 `proxy_media` 基线（54.45 µs），而不是 normal ticking；
     因此阶段 1 若要求对同语义旧路径 ≥10x，在本机 1000 legs 下不可达。三个选项：
     (a) 阶段 1 调整目标为接近 6.3 µs 经验 floor 的可达目标（需 Owner 定接受阈值）；
     (b) 阶段 2 纳入普通 bridge 后再以 normal ticking 为 10x 目标；
     (c) 换 Linux（epoll+recvmmsg/sendmmsg 可能降低 floor）或内核旁路后重测。
     在 Owner 决定前不能把 10x 阈值写死为阶段 1 验收。
5. 5000 legs 旧路径无法在本 macOS 主机实测：`ulimit -u`/`kern.maxprocperuid=2666`，
   仅 5000 个会话线程已超限。按 1000 legs 线性外推：ticking ≈18.7 cores、
   notimer ≈14.2 cores、proxy ≈13.6 cores（外推，未实测；5000 legs=2500 calls=5000
   legs/session threads >2666）。新数据面目标按同比例外推约 1.4–1.9 cores（未实测）。
6. 主验收负载由 v2 的 1000 calls(2000 legs) 调整为实测 500 calls(1000 legs)：
   本机 `MAX_CALLS=800`、进程线程上限 2666，1000 calls 会创建 4000 条会话/桥线程
   （旧路径不可行/近上限）；当前真实数据以 1000 legs 为主校准点，1000 calls/2000 legs
   留待 Linux 或新数据面（线程数大幅降低）再验证，已在此显式记录范围变更，需 Owner 确认。

## 2. Harness 与路径证明

实现：`tools/media-plane-bench/fs_stage0.c`（MPL 头 + modeline）、
`conf/freeswitch.xml`、`build_stage0.sh`、`run_stage0.sh`、`net_floor.c`。
编译：`sh tools/media-plane-bench/build_stage0.sh`（链接仓内 `libfreeswitch.la`，
不复制 RTP 逻辑）。

### 真实执行路径

- 真实核心初始化（`switch_core_init_and_modload`）与 builtin CORE_PCM/SOFTTIMER；
- 每 call 创建 2 个真实 `switch_core_session_t`，真实 `switch_media_handle` +
  `switch_core_media_prepare_codecs/negotiate_sdp/choose_ports/activate_rtp`，
  生成真实 `switch_rtp_t` socket；
- 真实 `switch_ivr_multi_threaded_bridge(sa, sb, ...)`、真实 bridge 线程与 peer 会话线程；
- 真实 UDP peer 在独立子进程，FS 侧 CPU 用 `getrusage(RUSAGE_SELF)` 的
  `utime+stime`（子进程 CPU 用 wait4 rusage 单独记入 `peer_cpu_s`，不计入被测 CPU）；
- warmup 1s、测量窗口（100 calls=3s，500 calls=2s）、idle 1s（停止 peer 发送但保持接收）。
- 100 calls：3 次重复；500 calls：单次（受主机噪声与运行成本限制，作为初步校准，
  冻结阈值前需按复审意见做 5+ 次交错轮换并控制 host 噪声）。

### 路径证明断言（每次运行写入 `path_proof`）

- `sessions == 2*calls`、`rtp_ready_legs == 2*calls`；
- 所有 bridge 双方 channel `CF_BRIDGED`（`bridges_active == calls`）；
- `pump_legs == 0`（确认非旧 pump）；
- mode 分离：`proxy` 时 `proxy_flag_legs == 2*calls`（注意 proxy_media 分支在生产
  代码中本身不启用软定时器，因此 `timer_legs=0` 是正确现象；文件/CLI 名称
  `proxy-ticking` 只是保留 `--timer` 默认参数，不代表 proxy 有 tick）；
  `normal ticking` 时 `timer_legs == 2*calls`、`notimer_flag_legs == 0`；
  `normal notick` 时 `timer_legs == 0`、`notimer_flag_legs == 2*calls`；
- `legs_forwarded == 2*calls`、`peer_rx_bad == 0`；
- `switch_core_media_get_stats()` 的 inbound/outbound packet_count > 0；
- oracle 结构门禁（版本/PT/长度/seq gap/SSRC/payload mismatch 为零）纳入 `path_ok`
  与进程退出码；normal ticking 的 `ts_jumps`（16–181）作为已知 legacy 时序现象单独
  记录，不纳入结构门禁（后续阶段 1 差分 oracle 必须按 legacy golden 冻结该字段）。

所有最终运行 `path_proof.ok == true` 且 `oracle.ok == true`（注意：当前
`fs_stage0.c` 的 `path_ok` 尚未包含 `seq_gaps/ssrc_changes/payload_mismatch`，
`oracle.ok` 也排除了 `seq_gaps/ts_jumps`，退出码只看 `path_ok`；这是已知门禁缺口，
阶段 1 前须按 `redesign-v4.md` §8.3 修正，不得把本句读作已实现自动门禁）；实际
pps 与目标偏差 <1%（Linux 5000 calls normal notick 为 -5.0%，见 Linux 报告）。

### 已知边界（诚实声明）

- harness 用 benchmark endpoint（`io_routines->read_frame/write_frame` 直接调用
  `switch_core_media_read_frame/write_frame`）驱动会话，**未经过 SIP/sofia**；但
  session/core media/bridge/switch_rtp/channel flags 与真实路径一致；SIP/SDP 协商阶段
  不在测量窗口内。阶段 1 需加真实 sofia smoke。
- 只测同 codec PCMU、20ms、无录音/RTCP/DTLS/SRTP/ICE、关闭 AUTOADJ（变量
  `disable_rtp_auto_adjust=true`）且 SDP 未协商 telephone-event/CN；与阶段 1 首期
  eligibility 一致，但不覆盖 RTCP（阶段 1 要支持，需补 RTCP baseline）。
- 指标中没有 syscall/pkt、p50/p99 延迟、丢包分层；CPU 分母是 peer 收到的转发包
  `drx`（实际 `cpu_us_per_rx_pkt` 应理解为 **每转发包成本**，分母 ≈FS RX 成功包数，
  但丢包/失败场景需分开报告 FS RX/TX/peer RX 计数——阶段 1 扩展）。
- 主机负载：测量期间有外部进程（node 等）与连续运行导致的 loadavg 波动；本次 JSON
  记录 `loadavg1_start/end`（500 ticking 起始 2.25，结束后因自身/残留线程 49.14；
  后续 100 reps 起始 30–45，1 分钟均值衰减影响调度）；因此 500 calls 单次数据仅作
  初步校准，冻结前需更大样本/交错轮换/受控主机。`fs_maxrss_kb`：100 calls ~93MB，
  500 calls ~383MB（含 1000 线程池/会话对象，是旧路径线程模型成本参考）。

## 3. 实测数据

### 3.1 100 calls（200 legs，50 pps/leg，3s 测量 + 1s warmup + 1s idle，3 次重复）

| 基线 | cpu_us/rx-pkt 中位 [min–max] | cpu_us/processed-pkt | cores 中位 [min–max] | core%/leg 中位 | idle cores 中位 | idle %/leg |
|---|---:|---:|---:|---:|---:|---:|
| normal ticking | 77.76 [71.48–88.26] | 38.88 | 0.778 [0.715–0.881] | 0.389% | 0.611 | 0.306% |
| normal notick | 76.84 [75.74–78.02] | 38.42 | 0.768 [0.757–0.780] | 0.384% | 0.0019 | 0.0009% |
| proxy_media | 70.26 [68.97–73.85] | 35.13 | 0.702 [0.690–0.739] | 0.351% | 0.0017 | 0.0009% |

### 3.2 500 calls（1000 legs，50 pps/leg，2s 测量 + 1s warmup + 1s idle，单次）

| 基线 | cpu_us/rx-pkt | cpu_us/processed-pkt | cores | core%/leg | idle cores | idle %/leg | maxrss | peer CPU |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| normal ticking | 74.66 | 37.35 | 3.733 | 0.373% | 4.663 | 0.466% | 385 MB | 1.62s |
| normal notick | 56.64 | 28.33 | 2.835 | 0.284% | 0.0016 | 0.0002% | 383 MB | 2.65s |
| proxy_media | 54.45 | 27.22 | 2.723 | 0.272% | 0.0015 | 0.0002% | 383 MB | 2.63s |

说明：500-call ticking 的 idle cores 4.66 反高于 load 时 3.73，与 ticking bridge 在无输入时
仍按定时器/静音/CNG 行为推进以及测量噪声有关；它明确显示 ticking 基线即使空载也还有
显著 CPU，而 notimer/proxy 空载接近 0。

### 3.3 平台下界（同机 `net_floor`，3 次；注意 ~20% 无节流丢包和单 socket 乐观性）

| 路径 | cpu_us/pkt median [min–max] |
|---|---:|
| `recv()` only（单线程紧循环） | 2.63 [2.54–2.65] |
| `recv()+sendto()` relay（收到约 80k/100k） | 6.29 [6.17–6.41] |

## 4. 10x 判据校准与建议

| 基线（500 calls/1000 legs） | 实测 cpu_us/rx-pkt | 10x 目标 | 相对 6.29µs 经验 floor 的乐观上界 | 判断 |
|---|---:|---:|---:|---|
| normal ticking | 74.66 | 7.47 | ~11.9× | 紧；未计事件循环/头改写，需 Stage1 实测 |
| normal notimer | 56.64 | 5.66 | ~9.0× | 低于经验 floor；同机 1000 legs 10x 不可达 |
| proxy_media | 54.45 | 5.45 | ~8.7× | 低于经验 floor；同机 1000 legs 10x 不可达 |

在 100 calls（200 legs）时 ticking/notick/proxy 的 10x 目标分别为 7.78/7.68/7.03µs；
notimer/proxy 略高于 6.29µs 经验 floor，但 500 calls 时已低于 floor。

**建议（待 Owner 决策，阶段 1 启动前置）**：

1. 阶段 1（proxy_media-only）应以其同语义基线 `proxy_media` 为主要对照；本机 1000 legs
   的 10x 目标低于经验 floor，**阶段 1 在 macOS 上无法承诺 10x**。可选路径：
   - 阶段 1 以“接近经验 floor（目标 ≤6.5–7 µs/rx-pkt，约 8–9× proxy）”作为过渡验收；
   - 或阶段 2 纳入普通 bridge 后以 normal ticking 为 10x 主目标；
   - 或换 Linux 主机（epoll+recvmmsg/sendmmsg 下界需实测）再冻结阈值。
2. 若 Owner 维持“三者都必须 10x”，本机物理上界不支持；必须改平台/内核路径或放宽，
   不允许在文档/基准中伪造不可达阈值。
3. 阶段 1 基准需补：RTCP enabled 基线、5+ 次交错轮换、受控/低负载主机、per-run 有效性
   判定、FS RX/TX 与 peer RX 分层计数、syscall/pkt、RSS、p99、sendto 失败/畸形包 oracle；
   1000 calls/2000 legs 在 Linux/新数据面验证，5000 legs 仅在外推/新数据面实测。
4. 空载 idle 目标：新数据面应保持 notimer/proxy 级别（≤~0.002 cores/1000 legs），
   不得引入 ticking 级空载成本。

## 5. 正确性 oracle 骨架

harness 对每个 peer leg 收到的转发 RTP 包做最小归一化协议校验，并输出 `oracle`：

- `bad_version`（非 RTP v2）、`bad_pt`（非预期 PT0）、`bad_len`（长度不符）；
- `seq_gaps`（同 leg 输出 seq 非连续）、`ts_jumps`（ts 非预期步进 160）、
  `ssrc_changes`、`payload_mismatch`（payload 与对端输入模式不一致）；
- `rx_packets`。

当前三基线（100/500 calls）：`bad_version/bad_pt/bad_len/seq_gaps/ssrc_changes/
payload_mismatch = 0`，结构门禁 `oracle.ok=true`；normal ticking `ts_jumps` 为
16–181/单次运行（notimer/proxy 为 0），反映 ticking 路径真实的静音/帧时序差异，
尚未逐包 trace 归因；阶段 1 必须按 legacy golden 冻结 ts 规则并对同输入流做
legacy vs new 差分 oracle，不复制实现。畸形包/CC/X/P/未知 PT/sendto 失败/负向
eligibility/pair 并发切换用例在阶段 1 加入。

## 6. 复现命令

```sh
sh tools/media-plane-bench/build_stage0.sh
BIN="$PWD/tools/media-plane-bench/fs_stage0" BUILD=0 sh tools/media-plane-bench/run_stage0.sh
# 单点示例
./tools/media-plane-bench/fs_stage0 --calls 500 --mode normal --timer ticking   --seconds 2 --warmup 1 --idle 1 --json /tmp/out.json --conf tools/media-plane-bench/conf
```

原始 JSON、floor JSONL、env.txt 位于 `docs/review/media-dataplane/stage0-data/`。
