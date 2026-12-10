# 双路光谱台架

所有记录均为惰性本地模拟器的正常来件，不控制设备。`LOT` 是本次来件号；`CALIB` 后为支路、标定编号、整数增益千分数与零点毫克，`CONVEYOR` 后为合成走带和曝光延时标定，`TRIGGER` 后为同批顺序号、支路、ADC 与积分窗宽度（微秒）。终端合计包含试样、重复读取和参考板。重读和参考板自身的量不作为试样质量；有多个可解释来源时，保持不确定范围。

`config/calibration_profiles.csv` 与 `board_windows.csv` 给实际支路、光学档位、板号及可比较曝光区间。`archive.csv` 保存旧的结算窗口和已计质量，下一次只能给其范围补证，不能把已计的曝光再累加。`next_lots.csv` 是同一次班次要受理的两个来件，给周期范围、最小试样质量、对混料率的上限、能耗和是否可用单路。`reacquire.csv` 定义候选方案的等待周期、安装占用和机时预算。周期均按运行中真实曝光所在的报告周期计。

`devices/bench.elf` 由实验室合成模拟器构建，只读取本地标准输入，在 Linux x86-64 上运行。随仓库的 Dockerfile 提供 Debian 12、GDB 13.1、CMake 和编译器。可在兼容 Linux 上运行 CMake 后用 CTest 检查来件是否能被原模拟器接受。这两个检查执行的是台架 ELF 的正常输入回放。


补来的 `combinations/detector.csv` 给重新读取的有效光谱窗、支路和质量误差范围。`batch_inventory.csv` 是同一班次仍可解释为试样、参考板及重读的来料范围。`external_receipts.csv` 保留可被当前多个窗口共同解释的已记账或可用回执。已记账的信用键在时间窗内只出现一次；真实光样的工作支路必须与账上窗口相容。卷宗中若多个来源同时相容，保留不同归属对两份下游质量承诺的影响。

## 结算辅助工具 `sort_settle`

`src/sort_settle.cpp` 是可复跑的 C++17 单文件工具（无第三方依赖），只读命令行给定的文件、从不修改来件。它把台架录音、两路校准和下一次分拣请求串成同一条班次时间线，并为每个曝光保留可追溯的证据链。

构建与核对（仓库内 CMake/CTest，建议在仓库外的构建目录中构建）：

```
cmake -S . -B build && cmake --build build && ctest --test-dir build
```

运行（可重复传入多份 `--lot`；输出用 `--report` 落盘，否则写到标准输出）：

```
build/sort_settle \
  --profiles config/calibration_profiles.csv --boards config/board_windows.csv \
  --archive config/archive.csv --next config/next_lots.csv \
  --reacquire config/reacquire.csv --detector combinations/detector.csv \
  --inventory combinations/batch_inventory.csv --receipts combinations/external_receipts.csv \
  --lot cases/lot_alpha.txt --lot cases/lot_beta.txt --report settlement_report.txt
```

工具的判定规则（与台架口径一致）：

- 台架原件按运行分开保存；即使两路的合计读数和曝光数相同，参考板窗口只在档案档位与该运行 `CALIB` 档位一致时才算可采证；单个读取口不能延伸另一支路已过期的档位。
- 积分窗窄于 `CONVEYOR` 曝光延时记为 PARTIAL（按宽度比例缩放结算量），零宽记为 MISSING；缺帧不用合计总量补正，已确认部分不被后续曝光覆盖。
- 落在 `archive.csv` 参考窗内的曝光只给旧账补证，其质量绝不重新累加；参考板/重读角色本身不计试样质量。
- 回执在整个短窗内逐支路核对，不按最近时间挑一条；同一未归档曝光受同一份光样余量约束，两个待办不能各自按最有利范围同时批准。
- 报告 14 节分别给出 carry（保留一条证实支路、另一条等待重采）与 renew（换参考板重新核准两路）的可行质量范围、能耗/时限/混料约束，以及下一批仍可用的额度；证据不足处以可查询的待核周期范围交出，并指出下一参考板应从哪个支路口进入。

`tests/verify.sh`（CTest 的 `full_verification` 用例）在同一次办理中回放原 `bench.elf`（逐字节比对冻结的标准输出、校验退出码与 stderr，并含重复序号的负面对照）并跑通辅助工具，前后哈希全部输入证明未失真，同时把进程钉在两个逻辑核、以 256 MiB RSS 与 30 秒为上限度量。
