# 对外契约快照与重复实现台账

本目录维护仓库级「可发现性优先」门禁的最小两件产物，供 `AGENTS.md` 协作章程的
合并前检查使用（零外部依赖、离线运行）：

1. **公开 API 契约快照**：`docs/contracts/public-api.txt`
   - 由 `tools/contracts/check_contracts.py` 从 `src/include/switch*.h` 的
     `SWITCH_DECLARE(...)` 声明机械提取（排除 platform/config/private 头），按
     `symbol<TAB>header` 排序保存；当前 1939 个公开符号。
   - 检查：`python3 tools/contracts/check_contracts.py --check`
     （漂移时非零退出并打印 removed/added 行）。
   - 更新（仅在明确接受 API 变更时）：`python3 tools/contracts/check_contracts.py --update`。
2. **重复实现台账 + 棘轮门禁**：`docs/contracts/duplicate-ledger.json`
   - 工具：`tools/contracts/check_duplicates.py`（扫描 `src/*.c` 函数体 token
     n-gram，`NGRAM=10`、`MIN_BODY=200`、`JACCARD=0.90`、`COMMON_SHINGLE_MAX=12`，
     参数与依据写在脚本头注）。
   - 检查：`python3 tools/contracts/check_duplicates.py --check`
     （未登记近似重复或过期台账均非零退出；`--selftest` 为负向夹具自测）。
   - 发现确实需要保留的近似实现时，在 ledger 中登记两条函数
     `file::symbol`、`disposition`、`role_separation` 与可复跑判据，不要调阈值隐藏。

其他权威契约入口：`docs/zig-build-parity.md`（Zig/autotools 行为与导出符号
parity）、`conf/vanilla/freeswitch.xml` 及其 `autoload_configs/*.xml`（运行时配置）、
`docs/review/media-dataplane/redesign-v4.3.md`（阶段 1 媒体数据面契约）。

运行检查：
```sh
python3 tools/contracts/check_contracts.py --check
python3 tools/contracts/check_duplicates.py --check
python3 tools/contracts/check_duplicates.py --selftest
```
