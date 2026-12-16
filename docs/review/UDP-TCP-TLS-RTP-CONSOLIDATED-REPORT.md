# UDP / TCP / TLS / RTP 完整测试报告（整合版）

日期：2026-12-16。分支：`feature/sip-io-uring-packet`。

本报告把控制面微基准、完整 FreeSWITCH 呼叫和 RTP 媒体数据面结果分开列示，避免把不同测试口径混为一个“性能提升倍数”。所有原始日志均保留在对应目录。

## 结论摘要

| 范围 | 结果 | 结论 |
|---|---|---|
| UDP SIP 控制面（tport 微基准） | OPTIONS 吞吐 +0.70%，INVITE +1.04%；CPU 分别 +0.05% / -1.85% | 与 epoll 基本持平，无 10× 控制面提升 |
| TCP SIP 控制面（tport 微基准） | OPTIONS 吞吐 -2.53%、CPU +2.56%；INVITE 吞吐 -0.73%、CPU +0.72%；p99 约低 6–18%，OPTIONS p999 反而高 34.18% | 吞吐接近，尾延迟指标不完全一致 |
| TLS SIP 控制面（tport 微基准） | OPTIONS 吞吐 +32.49%、INVITE +32.28%；CPU 分别 -24.52% / -24.39%，p99/p999 约低 98% | TLS 传输路径收益明显，但不是完整 NUA 生产压测 |
| 完整 FS TCP 呼叫 | 吞吐基本持平；撤回直写后 pooled p99/p999 为 36/88 ms，epoll 为 108/172 ms | 撤回 TCP 直写，完整呼叫结果更好 |
| 完整 FS TLS 呼叫 | pooled p99/p999 为 24/52 ms，epoll 为 28/52 ms | 保留 TLS 密文直写，尾延迟改善 |
| RTP 2000 calls（非约束 172） | 6.7532 us/pkt，传统 poll 77.0761 us/pkt | **11.41×** |
| RTP 5000 calls（非约束 172，4 轮中位） | 6.5278 us/pkt，传统 poll 68.4256 us/pkt | **10.48×** |
| RTP 5000 calls（8核/16 GiB 约束） | 7.8905 us/pkt，约 8.67× | **Owner 决定接受 8.67×** |
| RTP 5000 calls 稳定性（非约束） | 30/120/300 秒：6.3723 / 6.3847 / 6.9301 us/pkt，零丢包、零 oracle/path 错误 | 300 秒约 1.5 亿转发包，仍不是 30–60 分钟浸泡 |

## UDP 控制面

证据：`sip-io-uring/STAGE2-CONTROL-PLANE-PERFORMANCE.md` 与 `bench-data/`。

- OPTIONS：io_uring 24086.117 tps，epoll 23918.830 tps（+0.70%）；CPU/请求 71.9465 vs 71.9137 us（+0.05%）。
- INVITE：io_uring 24214.608 tps，epoll 23966.209 tps（+1.04%）；CPU/请求 70.6549 vs 71.9852 us（-1.85%）。
- 1000 warmup + 20000 measured，窗口 64；所有运行检查 RX/TX、错误和 fallback 计数。
- 结论：只有约 1% 差异，不支持 10× 控制面加速。

## TCP / TLS 控制面微基准

证据：`sip-io-uring/STAGE2-FULL-CALL-TCP-TLS-FASTPATH.md`、`bench-stream-fast-data/`。

| 场景 | io_uring vs epoll 吞吐 | CPU/请求 | p99 / p999 |
|---|---:|---:|---:|
| TCP OPTIONS | -2.53% | +2.56% | -6.16% / +34.18% |
| TCP INVITE | -0.73% | +0.72% | -17.57% / -20.00% |
| TLS OPTIONS | +32.49% | -24.52% | -98.20% / -98.03% |
| TLS INVITE | +32.28% | -24.39% | -98.20% / -97.97% |

- TCP 直写经三版本完整呼叫对照后撤回：直写 p99/p999 为 108/256 ms，撤回为 36/88 ms，epoll 为 108/172 ms。
- TLS 密文直写经 12 轮完整呼叫对照后保留：无在途密文时非阻塞直写，部分写/EAGAIN/EINTR 回退 io_uring。
- 24/24 微基准运行 `rc=0`；tport/TLS/6 个模式全部 PASS；当前验证日志在 `validation-fastpath-data/`。

## 完整 FreeSWITCH 呼叫（不是 tport 微基准）

证据：`fs-sipp-fast-data/` 与 `STAGE2-FULL-CALL-TCP-TLS-FASTPATH.md`。

- 真实 FreeSWITCH/mod_sofia + SIPp 标准 UAC：INVITE → 100/180/200 → ACK → 客户端 BYE → 200 OK。
- 8 核/16 GiB（CPUs 8-15），两个 SIPp 客户端，每组 5000 个完整呼叫，6 轮 A/B 交错。
- 三组 TCP 变体与 TLS 对照共 **138000 个完整呼叫，零失败**（TCP 90000、TLS 48000）；采用后端子集为 **54000**（撤回 TCP 30000、TLS 直写 24000），每次最终采样前 `show calls count = 0`。
- TCP：撤回直写后 pooled p99/p999 为 36/88 ms，epoll 为 108/172 ms；直写为 108/256 ms，故撤回。
- TLS：pooled p99/p999 为 24/52 ms，epoll 为 28/52 ms；保留 TLS 密文直写后尾延迟改善。
- 限制：`park` 无 RTP 时约 5 秒的挂断等待使完成速率不是最大容量指标；尾延迟随时间/负载波动，不宣称“始终更低”。

## RTP 媒体数据面

### 非约束 172 与传统 poll 对比

证据：`media-dataplane/STAGE1-OFFICIAL-POLL-COMPARISON.md` 与 `stage1-data/official-compare/`。

| 呼叫数 | 传统 poll us/pkt | io_uring us/pkt | 倍数 |
|---|---:|---:|---:|
| 2000 | 77.0761 | 6.7532 | **11.41×** |
| 5000（4 轮中位） | 68.4256 | 6.5278 | **10.48×** |

- 两轮 5000 短测中有一轮延迟异常，仍计入中位数；所有运行丢包/oracle/path 检查通过。
- 该结果是非约束主机的对照，不替代 8核/16 GiB 约束验收。

### 8核/16 GiB 约束

证据：`media-dataplane/STAGE1-8CORE-16G-172-REPORT.md` 与 `stage1-data/8c16g/`。

- 2000 calls/2 lanes：6.9207 us/pkt，达到 ≤7.71 门槛。
- 5000 calls/5 lanes：7.8905 us/pkt，约 8.67×；虽然低于原 10× 目标，**Owner 已明确接受该结果**。

### 稳定性

证据：`media-dataplane/STAGE1-5000-SOAK-EVIDENCE.md` 与 `stage1-data/soak/`。

- 30/120/300 秒：6.3723 / 6.3847 / 6.9301 us/pkt。
- 300 秒约 1.5 亿转发包，零丢包、零延迟裁剪、零 oracle/path 错误。
- 这只是 300 秒稳定性证据，不是 30–60 分钟浸泡，也不构成 SLA 保证。

## 统一限制与未决项

1. SIP 控制面没有 10× 加速；UDP 基本持平，TCP 吞吐接近，TLS 微基准收益明显。
2. RTP 非约束环境达到 10×；8核/16 GiB 的 5000 呼叫为 8.67×，Owner 已接受该档位结果。
3. 完整 FS 呼叫与 tport 微基准分开报告；TCP 直写因完整呼叫无收益而撤回，TLS 直写经完整呼叫验证后保留。
4. 30–60 分钟浸泡、更多主机/真实 RTP 生产容量验证仍是独立验收项。
5. 最终 fast-path 代码、测试、harness、报告和原始日志按独立评审流程提交；未评审通过的修改不合并。

## 主要证据索引

- UDP：`docs/review/sip-io-uring/STAGE2-CONTROL-PLANE-PERFORMANCE.md`
- TCP/TLS 微基准：`docs/review/sip-io-uring/STAGE2-TCP-PATH-OPTIMIZATION.md`
- 完整 FS 与最终 fast-path：`docs/review/sip-io-uring/STAGE2-FULL-CALL-TCP-TLS-FASTPATH.md`
- 当前验证日志：`docs/review/sip-io-uring/validation-fastpath-data/`
- RTP 传统 poll 对比：`docs/review/media-dataplane/STAGE1-OFFICIAL-POLL-COMPARISON.md`
- RTP 8核/16 GiB：`docs/review/media-dataplane/STAGE1-8CORE-16G-172-REPORT.md`
- RTP 稳定性：`docs/review/media-dataplane/STAGE1-5000-SOAK-EVIDENCE.md`
