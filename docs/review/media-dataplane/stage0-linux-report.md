# 阶段 0 Linux 报告：真实旧路径基线、net_floor 下界与 10x 判据校准

日期：2026-12-15。代码基线：`831329c032`（工作树含 Zig 构建修复与
`tools/media-plane-bench` harness；未修改核心媒体代码，未 push）。
原始数据：`docs/review/media-dataplane/stage0-data-linux/`（24 个 Stage 0 JSON、
`floor.jsonl`、`env.txt`、`logs/`；同目录 `zig-linux-parity.log`）。

## 0. Zig Linux 构建前置结果（本轮先完成）

- 机器：`wosai@172.19.68.217`（Ubuntu 22.04，80 vCPU Xeon Gold 6133 @2.5GHz，
  93GB RAM，GLIBC 2.35，Zig 0.17.0）。
- 依赖：系统 dev 包 + `/storage/wosai/fs-deps/prefix` 中的 spandsp 3.1.1、
  sofia-sip 1.13.20；autotools 参考产物在 `OUT/`，Zig 产物在
  `zig-out-linux-x86_64/`。
- 已按 `docs/zig-build-parity.md` 执行 Linux 校准流程：
  `extract.py --target-config linux` 重新生成/校准 `linux_macros.zig` →
  `build-all.sh --targets linux-x86_64 --clean` → `parity/run.sh --zig-dir
  zig-out-linux-x86_64 --auto-dir OUT`。
- 结果：`OK linux-x86_64 ... (modules=13)`，parity **26/26 PASS**，
  `exported symbol count (1873)`，详见 `zig-linux-parity.log`。
- 本轮修复：Linux host glibc 头一致使用、依赖前缀头优先、`-Wno-macro-redefined`、
  native Linux 目标补 host glibc 版本（`x86_64-linux-gnu.2.35`，否则链接依赖前缀
  `libsofia-sip-ua.so` 时出现 `pthread_once@GLIBC_2.34` 未定义符号）。
  详细记录已写入 `docs/zig-build-parity.md`。
- **阶段 0 Linux 数据全部使用 Zig 构建的 `libfreeswitch.so`**
  （`zig-out-linux-x86_64/lib/libfreeswitch.so`，sha256
  `69c38fe1f3c9bd1feb79f1f689f5ce696027317621e7407f220d222546d29c79`），
  不是 autotools 产物；`fs_stage0-zig` 的 DT_NEEDED/RPATH 已核对。

## 1. Linux 阶段 0 结论摘要

> **历史观察标注（Owner 决策前）**：本节 4/5 中“10x 不可达/不现实/不承诺”是基于
> 当时 naive 单线程 epoll-relay floor 的初步观察，**已被 Owner 2026-12-15 决策
> （10x 不放宽不降档，Linux 2000/5000 calls 为固定目标）及 v4.2/v4.3 取代**；
> naive floor 不是物理墙，须按实测差距继续优化（多 lane/批量/busy-poll/io_uring/
> AF_XDP 等）。保留本节作为原始数据解释记录。

1. 在 172 上用真实 FreeSWITCH 路径（真实 session、media handle、SDP/SDP
   negotiate、switch_rtp socket、`switch_ivr_multi_threaded_bridge()`、
   真实 UDP peer）完成 24 次运行（100/500 各 3 重复；2000/5000 各 1 次；
   5000 normal notick pps -5% 按 v4.2 有效 run 规则标 preliminary/acceptance:false）：
   - 100 calls（200 legs）× 3 重复 × 3 基线；
   - 500 calls（1000 legs）× 3 重复 × 3 基线；
   - 2000 calls（4000 legs）× 1 次 × 3 基线；
   - 5000 calls（10000 legs）× 1 次 × 3 基线（旧路径可运行，未触发 macOS
     的 maxprocperuid/线程上限问题）。
   全部运行的 `path_proof.ok == true`、`oracle.ok == true`（结构门禁 0 错），
   实际 pps 除 5000-call normal notick 为 474885/500000（-5.0%）外均在目标 ±0.5%
   以内（见 JSON `tx_pps_actual`）。
2. Linux 旧路径每转发包 CPU（`cpu_us_per_rx_pkt`，分母为 peer 收到并校验的
   转发包 `drx`，同时输出双方向口径 `cpu_us_per_processed_pkt`）：
   - 500 calls/1000 legs：normal ticking **72.32 µs**（3.62 cores，idle 2.42
     cores）、normal notick **86.48 µs**（4.33 cores，idle 0.0015 cores）、
     proxy_media **76.74 µs**（3.84 cores，idle 0.0014 cores）。
   - 2000 calls/4000 legs：normal ticking **82.75 µs**（16.56 cores，idle 11.84）、
     normal notick **88.20 µs**（17.65 cores，idle 0.003）、
     proxy_media **77.08 µs**（15.43 cores，idle 0.003）。
   - 5000 calls/10000 legs：normal ticking **80.32 µs**（40.25 cores，idle 38.39）、
     normal notick **69.64 µs**（32.92 cores，idle 0.004，pps 474885）、
     proxy_media **68.43 µs**（34.23 cores，idle 0.004）。
   旧路径在 Linux 上 100/500/2000/5000 calls 均为约 68–88 µs/rx-pkt，且
   normal ticking 即使停流后 idle 仍约 0.24–0.38 cores/100 legs（5000 calls idle
   38.4 cores），证明会话线程/定时器模型空载成本随 leg 线性增长；notick/proxy
   空载接近 0。
3. Linux `net_floor`（同机独立 sender 子进程；单线程紧循环无节流 flood，
   3 次中位）：
   - 仅 `recv()`：**3.11 µs/pkt**（3.06–3.12，收到 100k/100k）；
   - `recv()+sendto()` flood relay：**8.03 µs/pkt**（7.90–8.65，收到约
     47k/100k，约 53% 无节流丢包）；
   - `recvmmsg()+sendmmsg()` 批量 flood：**5.96 µs/pkt**（5.91–6.10，收到约
     63k/100k）。
   - 节流 epoll（每 fd 50pps，与 Stage 0 腿数相同的 fds）见 §3；低负载
     （200/1000 fds）时 epoll-recv 约 10–10.3 µs、epoll-relay 约 13–17.6 µs；
     高负载（4000/10000 fds）时 epoll-recv 约 3.9–4.1 µs、epoll-relay 约
     5.9–6.5 µs（但单线程实际 pps 分别约 170k/154k，10000 fds 未达到目标
     500kpps；epoll-recv 10000 fds 受 sender 进程限制也只有约 219kpps）。
4. 10x 校准结论（Linux 实测，按同语义旧路径基线 / 10）：
   - 100 calls 与 500 calls：旧路径 10x 目标约 **6.8–8.7 µs/rx-pkt**；但同负载
     的节流 epoll-relay 经验下限为 **13.1–17.6 µs/pkt**（50pps/腿低批量，
     每包唤醒/系统调用固定成本高），**10x 在该负载段不可达**；即便用无节流
     单线程 flood relay 8.03 µs 作乐观参照，500 calls 的 proxy 目标 7.67 µs
     也略低于它。
   - 2000 calls：旧路径 proxy 目标 **7.71 µs**、notick **8.82 µs**、ticking
     **8.28 µs**；同负载 epoll-relay 实测 **5.87 µs/pkt**（实际 170k/200k pps，
     单线程约 1 core 饱和），相对 proxy 目标有约 1.3× 余量。**这是当前 Linux
     数据中唯一 10x 看起来可能可达的档位**，但余量仍薄，需减少 RTP 解析/头改写/
     路由开销并验证多 lane 批量实现。
   - 5000 calls：旧路径目标 proxy **6.84 µs**、notick **6.96 µs**、ticking
     **8.03 µs**；epoll-relay 实测 **6.48 µs/pkt**，但它是在约 154kpps（单线程
     饱和）测得，目标 500kpps 需要多 lane 扩展；且按 500kpps × 6.48µs ≈
     3.24 cores 的 socket 下界已占 proxy/notick 目标 3.4/3.3 cores 的
     ~94–95%，几乎不给 FS 协议处理留预算。**当前 floor 下 5000 calls 的 proxy/
     notick 10x 不现实，ticking 也只有约 20% 余量**；要承诺 5000 calls 10x 需要
     新的数据面下界（批量收发/更轻 socket 路径/内核旁路）或调整负载/阈值。
5. 与 macOS 对照：Linux 旧路径 68–88 µs 与 macOS 54–78 µs 同一量级（Xeon 2.5GHz
   单核较慢，调度上下文切换成本更高）；Linux flood recv/relay 3.11/8.03 µs vs
   macOS 2.63/6.29 µs。Linux 的优势是 80 核可实测 2000/5000 calls 与 epoll 模式；
   但 50pps/腿低负载下 epoll 唤醒固定成本使 100/500 calls 的 10x 仍不可达。

## 2. Harness 与路径证明

- 实现：`tools/media-plane-bench/fs_stage0.c`（MPL header + modeline）、
  `conf/freeswitch.xml`、`build_stage0.sh`、`run_linux_stage0.sh`、
  `net_floor.c`。Linux 构建脚本 `build_stage0.sh` 在 `ZIG_DIR` 存在时链接
  Zig `libfreeswitch.so`（本报告全部数据如此）。
- 真实路径不变：`switch_core_init_and_modload`、builtin CORE_SOFTTIMER/PCM/SPEEX、
  每 call 2 个真实 session + `switch_media_handle` + SDP negotiate +
  `switch_core_media_choose_ports/activate_rtp` + 真实 `switch_rtp_t` socket、
  真实 `switch_ivr_multi_threaded_bridge()`；`proxy` 模式设置 `CF_PROXY_MEDIA`，
  `normal` 模式不设置；`notick` 通过 `rtp_notimer_during_bridge=true`；指标口径
  与 macOS 报告一致（`RUSAGE_SELF` CPU，peer 在独立子进程，`peer_cpu_s` 单列）。
- 本轮 harness 修正（仅 benchmark 工具，不改核心媒体代码）：
  - `--peer-workers` 自动 `ceil(legs/1000)`（200/1000 legs 1 worker，4000 legs
    4，10000 legs 10）。原因：单 peer 进程在 2000/5000 calls 时 `poll()` 扫描
    数千 fd + 单线程 send/recv 成为瓶颈（首轮单 worker 2000 calls 只能发
    ~118k/200k pps，5000 calls 只能 ~50k/500k pps）；多 worker 后 2000 calls
    实测 200182/200000 pps、5000 calls ticking/proxy ~500k pps，peer 不再是
    限速点，FS 侧测量更 faithful。peer 进程 CPU 仍不计入 FS CPU。
  - JSON 增加 `peer_workers` 字段；修正 Linux `%llu` vs `uint64_t` 编译警告并
    在 `net_floor.c` 补 `sys/mman.h`；`build_stage0.sh` 支持 Zig 产物链接。
- 路径证明（每次运行均记录在 JSON）：
  - `sessions == 2*calls`、`rtp_ready_legs == 2*calls`、`pump_legs == 0`、
    `bridges_active == calls`、`legs_forwarded == 2*calls`、`peer_rx_bad == 0`、
    `peer_tx_errors == 0`、`rtp_stats_in/out_packets > 0`；
  - `normal ticking`：`timer_legs == 2*calls`、`notimer_flag_legs == 0`；
    `normal notick`：`timer_legs == 0`、`notimer_flag_legs == 2*calls`；
    `proxy`（`--timer ticking` 参数仅为保留默认 CLI，生产 proxy_media 本身不
    启用软定时器）：`proxy_flag_legs == 2*calls`、`timer_legs == 0`；
  - oracle 结构门禁 `bad_version/bad_pt/bad_len/seq_gaps/ssrc_changes/
    payload_mismatch == 0`；`ts_jumps` 单独记录（本批仅 normal ticking 的 6 次
    运行出现 1–23 个，notick/proxy 全为 0；macOS 报告已说明它不纳入结构门禁）。
- 环境/限制：`env.txt` 记录 `git 831329c032`、Ubuntu 22.04、kernel 5.15、
  Xeon Gold 6133 80 cores、`ulimit -n 65535`、`ulimit -u 383701`；矩阵期间
  loadavg 约 9–16（start 19.93 / end 15.82，受此前 5000-call 残留与主机其它
  负载影响但测量时 CPU 约 95% 空闲）。仍存在 macOS 报告列出的边界：benchmark
  endpoint 非 sofia/SIP、单 codec PCMU、无 RTCP/录音/DTLS/SRTP/ICE、关闭
  AUTOADJ、无掉包/畸形包/负向 eligibility 覆盖。

## 3. Stage 0 Linux 实测数据

注：表中标 “3 rep 中位” 的为中位数（括号为 min–max）；2000/5000 calls 在 172
上为单次（运行成本/主机共享限制），但仍记录实际 pps/oracle。`cpu_us/rx-pkt`
分母为 peer 收到的转发包；`processed-pkt` 为 `(peer_tx + peer_rx)` 双方向口径。

### 3.1 100 calls（200 legs，50 pps/leg，3s 测量 + 1s warmup + 1s idle，3 次）

| 基线 | cpu_us/rx-pkt 中位 [min–max] | processed-pkt | cores 中位 [min–max] | core%/leg | idle cores 中位 | idle %/leg |
|---|---:|---:|---:|---:|---:|---:|
| normal ticking | 73.68 [72.79–74.10] | 36.84 | 0.737 [0.728–0.741] | 0.369% | 0.4733 | 0.237% |
| normal notick | 80.96 [76.80–82.25] | 40.47 | 0.809 [0.768–0.823] | 0.405% | 0.0011 | 0.0006% |
| proxy_media | 71.75 [69.41–73.47] | 35.88 | 0.717 [0.694–0.735] | 0.359% | 0.0013 | 0.0007% |

### 3.2 500 calls（1000 legs，50 pps/leg，2s 测量 + 1s warmup + 1s idle，3 次）

| 基线 | cpu_us/rx-pkt 中位 [min–max] | processed-pkt | cores 中位 [min–max] | core%/leg | idle cores 中位 | maxrss | peer_cpu_s |
|---|---:|---:|---:|---:|---:|---:|---:|
| normal ticking | 72.32 [71.83–72.74] | 36.16 | 3.616 [3.592–3.637] | 0.362% | 2.4157 | 287 MB | 3.64 |
| normal notick | 86.48 [84.94–87.04] | 43.24 | 4.325 [4.249–4.353] | 0.433% | 0.0015 | 287 MB | 2.90 |
| proxy_media | 76.74 [74.80–78.67] | 38.36 | 3.839 [3.741–3.936] | 0.384% | 0.0014 | 287 MB | 2.84 |

### 3.3 2000 calls（4000 legs，50 pps/leg，2s 测量 + 1s warmup + 1s idle，单次）

| 基线 | pps 实际/目标 | cpu_us/rx-pkt | processed-pkt | cores | core%/leg | idle cores | maxrss | peer_cpu_s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| normal ticking | 200127/200000 | 82.75 | 41.38 | 16.563 | 0.414% | 11.843 | 1069 MB | 14.99 |
| normal notick | 200182/200000 | 88.20 | 44.10 | 17.653 | 0.441% | 0.003 | 1069 MB | 12.59 |
| proxy_media | 200113/200000 | 77.08 | 38.54 | 15.425 | 0.386% | 0.003 | 1068 MB | 12.34 |

### 3.4 5000 calls（10000 legs，50 pps/leg，2s 测量 + 1s warmup + 1s idle，单次）

| 基线 | pps 实际/目标 | cpu_us/rx-pkt | processed-pkt | cores | core%/leg | idle cores | maxrss | peer_cpu_s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| normal ticking | 501130/500000 | 80.32 | 40.16 | 40.251 | 0.403% | 38.388 | 2632 MB | 37.22 |
| normal notick | 474885/500000 | 69.64 | 34.74 | 32.916 | 0.329% | 0.004 | 2634 MB | 35.73 |
| proxy_media | 499488/500000 | 68.43 | 34.24 | 34.226 | 0.342% | 0.004 | 2631 MB | 34.66 |

说明：5000-call normal ticking 的 idle 38.4 cores 与 100/500/2000 的 ticking
idle（0.47/2.42/11.84 cores，约 0.38–0.48 cores/100 legs）线性一致，是旧会话
线程/20ms softtimer 模型空载成本；notick/proxy idle 始终 ≈0.004 cores/10000 legs，
验证了事件循环数据面的空载目标可设为 ≤0.01 cores/10000 legs（旧 proxy 水平）。

## 4. Linux net_floor 下界

原始 `floor.jsonl` 共 25 条（flood 3 模式 ×3 次；epoll-recv/relay ×4 leg 规模
×2 次）。`epoll-*` 参数为 `fds pps_per_fd=50 seconds=2`，对应 100/500/2000/5000
calls 的 2N legs；epoll-relay 的接收端 sink 无消费者，属于乐观 syscall 下界，
不能当作已交付吞吐。实际 pps 由 JSON `actual_pps` 给出。

| 路径 | 规模/条件 | cpu_us/pkt 中位 [min–max] | 实际 pps 中位（目标） | 备注 |
|---|---|---:|---:|---|
| recv（flood） | 单 socket 无节流 | 3.11 [3.06–3.12] | 收到 100000/100000 | 仅 recv，无解析/转发 |
| relay（flood） | 单 socket 无节流 | 8.03 [7.90–8.65] | 收到 47411/100000 | 约 53% 无节流丢包，乐观 |
| recvmmsg+sendmmsg | 单 socket 批量 32 | 5.96 [5.91–6.10] | 收到 62992/100000 | Linux 批量 syscall，约 37% 丢包 |
| epoll-recv | 200 fds @50pps | 10.27 [10.25–10.30] | 9991 (10000) | 低批量，每包一次 epoll wake+recv |
| epoll-relay | 200 fds @50pps | 17.60 [17.49–17.72] | 9991 (10000) | 低批量，加 sendto |
| epoll-recv | 1000 fds @50pps | 9.91 [9.71–10.11] | 49943 (50000) | |
| epoll-relay | 1000 fds @50pps | 13.09 [12.13–14.06] | 49945 (50000) | |
| epoll-recv | 4000 fds @50pps | 4.12 [4.04–4.21] | 193271 (200000) | 接近目标，批量摊薄固定成本 |
| epoll-relay | 4000 fds @50pps | 5.87 [5.86–5.87] | 169927 (200000) | 单线程约 1 core 饱和；sink 不读 |
| epoll-recv | 10000 fds @50pps | 3.92 [3.90–3.95] | 219494 (500000) | sender 单进程限制，未到目标 |
| epoll-relay | 10000 fds @50pps | 6.48 [6.40–6.56] | 153740 (500000) | 单线程饱和；目标需多 lane |

结论：Linux syscall 下界本身随批量/并发变化很大：低负载（50pps/腿、200–1000
fds）每包约 10–17.6 µs；高负载（4000–10000 fds）降到约 3.9–6.5 µs，但单线程
epoll 环路只能处理约 150–220kpps，500kpps 需要多 lane 均摊（per-pkt floor 是否
仍约 6.4 µs 需补多 lane floor 实测）。`recvmmsg+sendmmsg` 单 socket 5.96 µs 表明
批量收发能降低 per-pkt 成本，但 50pps/腿时每 fd 每 20ms 仅 1 包，单 fd 批量
收益有限，需结合多 fd/多 lane。

## 5. 10x 判据校准（Linux 172 实测；Owner 决策前历史记录）

下表以 50pps/leg 的实测旧路径 `cpu_us/rx-pkt` 除以 10 得 10x 目标，并与同腿数
对应的 epoll-relay floor 比较（“floor” 是特定 net_floor 序列的经验下界，不是
普适物理常数；2000/5000 的 epoll-relay 受单线程 pps 限制，见 §4）：

| calls (legs) | 基线 | 实测 µs/rx-pkt | 10x 目标 µs | 同负载 epoll-relay floor µs | floor/目标 | 判断 |
|---:|---|---:|---:|---:|---:|---|
| 100 (200) | normal ticking | 73.68 | 7.37 | 17.60 | 2.39× | 不可达（低批量 epoll 成本） |
| 100 (200) | normal notick | 80.96 | 8.10 | 17.60 | 2.17× | 不可达 |
| 100 (200) | proxy_media | 71.75 | 7.18 | 17.60 | 2.45× | 不可达 |
| 500 (1000) | normal ticking | 72.32 | 7.23 | 13.09 | 1.81× | 不可达 |
| 500 (1000) | normal notick | 86.48 | 8.65 | 13.09 | 1.51× | 不可达 |
| 500 (1000) | proxy_media | 76.74 | 7.67 | 13.09 | 1.71× | 不可达 |
| 2000 (4000) | normal ticking | 82.75 | 8.28 | 5.87 | 0.71× | 可能，余量 1.41× |
| 2000 (4000) | normal notick | 88.20 | 8.82 | 5.87 | 0.67× | 可能，余量 1.50× |
| 2000 (4000) | proxy_media | 77.08 | 7.71 | 5.87 | 0.76× | 可能，余量 1.31×（首期主档） |
| 5000 (10000) | normal ticking | 80.32 | 8.03 | 6.48* | 0.81× | 紧，仅 ~1.24× 余量（*154kpps 测得） |
| 5000 (10000) | normal notick | 69.64 | 6.96 | 6.48* | 0.93× | 几乎无余量，不可承诺 |
| 5000 (10000) | proxy_media | 68.43 | 6.84 | 6.48* | 0.95× | 几乎无余量，不可承诺 |

补充：Linux 无节流单线程 flood relay floor 8.03 µs；在 500 calls 时 proxy 目标
7.67 µs 仍略低于该乐观 floor；100 calls proxy 目标 7.18 µs 也低于 8.03 µs；只有
`recvmmsg`（5.96）和 recv-only（3.11）低于目标，但它们不是完整 relay 路径。

### Owner 决策更新与阈值结论

Owner 已明确：**10x 验收不放宽、不降档；生产档 2000/5000 calls 的 10x 是目标**。
本报告的 naive 单线程 epoll-relay floor 只是低批量模型，不是物理墙；后续补测的
多 lane + recvmmsg/sendmmsg floor 与优化结果见 §7。阶段 1 必须用真实 zero-copy
lane 实现与生产级 floor 证明能否达到 10x；达不到按实测差距继续优化实现/floor，
不改口径。仍保留的观察：

- 100/500 calls 的 naive epoll 每包成本高（13–17.6 µs）是低批量/每包唤醒固定成本
  的测量现象；阶段 1 生产档主验收为 2000/5000 calls（2000 calls=4000 legs=200kpps，
  5000 calls=10000 legs=500kpps），需用多 lane/批量/异步 I/O 实测。
- 旧路径基线（proxy_media legacy）仍作为同语义对照；normal ticking 仅参考，不作为
  proxy-only 阶段 1 的通过分母（G1/V3-02）。

## 6. 复现命令

```sh
# 在 172 的 /storage/wosai/freeswitch-linux（已按 docs/zig-build-parity.md 构建）
export PATH=/storage/wosai/tools/zig-0.17.0:$PATH
export PKG_CONFIG_PATH=/storage/wosai/fs-deps/prefix/lib/pkgconfig
export FS_DEPS_PREFIX=/storage/wosai/fs-deps/prefix
export LD_LIBRARY_PATH=/storage/wosai/fs-deps/prefix/lib
FS_DEPS_PREFIX=/storage/wosai/fs-deps/prefix \
  ZIG_DIR=$PWD/zig-out-linux-x86_64 \
  sh tools/media-plane-bench/build_stage0.sh $PWD/tools/media-plane-bench/fs_stage0-zig
bash tools/media-plane-bench/run_linux_stage0.sh \
  "$PWD/docs/review/media-dataplane/stage0-data-linux"
```

单点示例（链接 Zig 库的 `fs_stage0-zig`）：

```sh
tools/media-plane-bench/fs_stage0-zig --calls 2000 --mode proxy --timer ticking \
  --seconds 2 --warmup 1 --idle 1 --json /tmp/out.json \
  --conf tools/media-plane-bench/conf
```

远端数据与本地副本：`docs/review/media-dataplane/stage0-data-linux/`
（24 JSON + floor.jsonl + env.txt + logs/）；Zig parity 日志：
`docs/review/media-dataplane/zig-linux-parity.log`。


## 7. 补测：多 lane + recvmmsg/sendmmsg 生产级 floor（2026-12-15）

工具：`tools/media-plane-bench/lane_floor.c`（新增；独立 peer 子进程按 50pps/leg
paced 发送，lane 线程持有同族 alias UDP fd，最小 12B 头解析/seq 改写后经同一 fd
发回对端 peer；CPU 用 `RUSAGE_SELF` 只计 lane 进程；JSON 记录 offered/actual pps、
rx、cpu_us/pkt、events/poll、recvmmsg/sendmmsg 调用、batch>1 比例、幂次桶
p50/p99 延迟近似下界）。原始数据：`stage0-data-linux/lane-floor.jsonl`（11 条）。
全部 500kpps 档 `tx_pps_actual` ≈ 500k；下表 `cpu_us_per_offered_pkt` = FS CPU /
(legs×50pps×seconds)，`cpu_us_pkt` 按 peer rx 计，`rx` 含 warmup 尾部 backlog 时
以 offered 口径为主。

| legs (calls) | mode | lanes | offered pps | rx_pps_actual | cores | cpu_us/offered-pkt | p50/p99 bucket lower (us) | 判定 |
|---:|---|---:|---:|---:|---:|---:|---:|---|
| 4000 (2000) | epoll | 1 | 200k | 142062 | 0.999 | 5.00 | 524288 / 524288 | 丢包（71%），单 lane 饱和 |
| 4000 (2000) | epoll | 2 | 200k | 200004 | 1.451 | 7.26 | 512 / 4096 | lossless |
| 4000 (2000) | mmsg(b16) | 1 | 200k | 200912 | 1.000 | 5.00 | 32768 / 65536 | 含 warmup backlog，32–65ms 延迟 |
| 4000 (2000) | mmsg(b16) | 2 | 200k | 200001 | 1.466 | 7.33 | 512 / 4096 | lossless |
| 10000 (5000) | epoll | 2 | 500k | 263481 | 2.000 | 4.00 | 524288 / 524288 | 丢包（53%），2 lane 饱和 |
| 10000 (5000) | epoll | 4 | 500k | 530274 | 3.939 | 7.88 | 65536 / 131072 | 含 warmup backlog，延迟高 |
| 10000 (5000) | epoll | 8 | 500k | 499977 | 5.429 | 10.86 | 512 / 2048 | lossless，低延迟但 CPU 高 |
| 10000 (5000) | mmsg(b16) | 2 | 500k | 399368 | 2.004 | 4.01 | 262144 / 524288 | 丢包（约 20%） |
| 10000 (5000) | mmsg(b16) | 4 | 500k | 501877 | 3.984 | 7.97 | 8192 / 32768 | 含 warmup backlog，延迟高 |
| 10000 (5000) | mmsg(b16) | 6 | 500k | 500002 | 4.530 | 9.06 | 512 / 4096 | lossless，低延迟 |
| 10000 (5000) | mmsg(b16) | 8 | 500k | 499984 | 5.332 | 10.66 | 512 / 2048 | lossless，低延迟 |

注：`rx_pps_actual`、CPU 均来自测量窗口差分（`rx` 可能包含 warmup 尾部 backlog，
故可能略高于 offered；标注“lossless”表示测量窗口 tx/rx 比率 ≥99.9%，含 backlog
说明实际未丢包）。p50/p99 为幂次桶下界（实际区间 [2^i, 2^(i+1)) us），仅近似；
`events/polls/recvmmsg_calls/batches_gt1` 为进程累计值（含 warmup/drain），不可与
测量窗口直接相除。原始逐行见 `stage0-data-linux/lane-floor.jsonl`。
观察：

- 多 lane 已证明 2000 calls（200kpps）可 lossless 且 floor 低于 proxy legacy
  10x 目标 7.71µs（epoll 2 lane 7.26µs；mmsg 1 lane 5.00µs 但 32–65ms 队列延迟，
  生产需延迟约束）；5000 calls（500kpps）4 lane epoll/mmsg 可 lossless，当前
  `cpu_us/offered-pkt` 约 7.9µs，略高于 proxy legacy 10x 目标 6.84µs（约 15%
  差距），且 4 lane 延迟桶偏高（8–32ms+）；6/8 lane 延迟低（512/2048–4096µs）
  但 CPU/pkt 9–10.7µs。说明 naive 多 lane syscall 模型仍受每包 epoll/recv/send
  系统调用成本与 kernel loopback 竞争限制，**不是 10x 的物理墙**：下一步阶段 1
  需实测优化（减少每包 syscall 的批量吸收/io_uring multishot、busy-poll、
  AF_XDP、优化 epoll 批处理/控制边界、降低额外内存清零/结构初始化开销等），
  并用真实 lane 实现和实测证明 10x；不得把当前 naive floor 作为降档依据。
- 当前 `lane_floor` 仍是简化模型（未含 RTCP、时间轮、路由表、packet pool、真实
  FS session 开销）；阶段 1 floor 需支持 RTCP fd、p99 精确统计、多轮重复和
  有效 run 判定。

## 8. 追加：真实 lane 原型与 io_uring multishot/batch floor（2026-12-15）

- 新增 `tools/media-plane-bench/lane_impl_bench.c`：直接链接阶段 1 核心原型
  `src/switch_media_plane.c`（真实 slot/token 校验、地址/头校验、seq/SSRC 改写、
  epoll lane 线程、leg/RTCP ring 原语）做 50pps/腿 live UDP relay 基准：
  - 2000 calls（4000 legs）/2 lane/200kpps：lossless，**7.23 µs/offered-pkt**，
    1.45 cores，p50/p99 桶 512/2048 µs；
  - 5000 calls（10000 legs）/4 lane/500kpps：3.70 cores，7.40 µs，约 2.8% 丢包
    （4 lane epoll 饱和）；6 lane lossless **8.63 µs**，p50/p99 512/1024 µs。
  - 说明当前 epoll lane 原型与 naive floor 同量级（受每包 recvfrom/sendto 两个
    系统调用限制），尚未达到生产 10x 目标，需按 Owner 要求继续优化。
- 新增 `tools/media-plane-bench/lane_uring_bench.c`（liburing 2.0，Linux 5.15，
  16k 深度 io_uring，per-leg 单 buffer，recv 完成→sendmsg→send 完成→rearm recv；
  多 lane 线程；peer workers 独立进程；原始数据 `stage0-data-linux/lane-uring.jsonl`）：

| legs (calls) | lanes | offered pps | rx/tx 比率 | cores | cpu_us/offered-pkt | p50/p99 桶下界 (µs) | 判定 |
|---:|---:|---:|---:|---:|---:|---:|---|
| 4000 (2000) | 1 | 200k | 99.8% | 1.00 | 5.00 | 8192/8192 | 延迟高，diagnostic |
| 4000 (2000) | 2 | 200k | 99.99% | 1.26 | 6.31 | 512/2048 | lossless，p99≥2ms |
| 4000 (2000) | 4 | 200k | 99.96% | 1.42 | 7.12 | 512/2048 | lossless |
| 10000 (5000) | 2 | 500k | 66% | 2.00 | 4.00 | 524288/524288 | 吞吐不足 |
| 10000 (5000) | 4 | 500k | 99.98% | 3.06 | **6.13** | 512/8192 | lossless，**低于 5000-call proxy 10x 目标 6.84µs**（p99 bucket 偏大） |
| 10000 (5000) | 6 | 500k | 99.99% | 3.42 | **6.85** | 512/2048 | lossless，p99≥2ms，接近目标 |
| 10000 (5000) | 8 | 500k | 99.99% | 3.42 | 6.83 | 512/2048 | lossless，p99≥2ms |

- 结论：io_uring 批量提交/多 lane 把 5000 calls（500kpps）lossless 的 per-offered-pkt
  从 epoll 原型 7.4–8.6 µs 压到 **6.13–6.85 µs**，已触及/低于 proxy legacy 10x
  目标 6.84 µs；2000 calls 也低于 7.71 µs 目标。延迟桶是下界且 4 lane p99 桶为
  8192（实际 8–16ms），6/8 lane p99 桶 2048（2–4ms）；需要 Stage1 精确 p99、
  6 次重复/有效 run 和真实 lane 集成（并在 core 中以可选 backend 实现 io_uring +
  epoll fallback），按 Owner 要求继续压延迟/成本，不降档不改口径。
