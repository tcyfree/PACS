# MQSim 相关工作配置

设备参数位于 `ssdconfig.xml` 的 `Device_Parameter_Set`。每次可启用一种写入分配策略。

PACS-Avg 和 PACS-Fine 共用逐 WL 的 NAND 延迟。每块 534 页，`PageID // 3` 对应 WL0–177，两份系数 CSV 在 P/E 300、1000、3000、5000 处标定，运行时根据物理块已完成的擦除次数线性插值。参见 [PACS-Avg 配置](configs/wl178/pacs-avg.xml)和 [PACS-Fine 配置](configs/wl178/pacs-fine.xml)。

默认设备的四档 Micron B47R TLC 写延迟列在 `Wordline_Program_Latencies_By_PE` 中，物理块的擦除次数达到 `Profile` 阈值时切换档位。XML 的单位为 ns，下表换算为 µs。参见[默认设备配置](ssdconfig.xml)。

| 物理块已完成擦除次数 | 采用的 P/E 曲线 | 平均 tPROG（µs） | 最大 tPROG（µs） |
| --- | ---: | ---: | ---: |
| 0–999 | 300 | 1459.57 | 2047 |
| 1000–2999 | 1000 | 1456.19 | 2092 |
| 3000–4999 | 3000 | 1452.10 | 2047 |
| 5000 及以上 | 5000 | 1447.79 | 2045 |

三份配置在预填充之前以设备种子 `321` 初始化每个物理块的擦除计数。`Initial_Block_PE_Range_Starts` 设为 `0 1000 3000 5000`，上界取 `Block_PE_Cycles_Limit - 1`（9999）。每个块先等概率抽取上述四个区间之一，再在区间内均匀抽取一个整数。相同种子和几何下，同一物理地址在所有策略、温度、trace、倍率中获得相同的初始值。结果 XML 的 `Initial_Block_PE` 记录种子、各档块数和按物理地址顺序计算的初始磨损指纹。省略 `Initial_Block_PE_Range_Starts` 时所有块从零开始。

旧格式也可使用单独的 `Wordline_Program_Latencies` 固定整次仿真的 WL 延迟。若旧配置同时指定两种表，该单表用于第一次达到 `Profile` 阈值前的写入。

原配置的 P/E 300 表以报告第 9 页 P/E 1000 的 174 个可读箱体中点估计逐 WL 形状，WL0、88、89、177 用 P/E 300 均值补齐。三组新增表沿用该形状，按图示均值和峰值标定。P/E 1000 在原表均值两侧分别线性标定，使 WL100–104 的最低值也符合图示的 1214 µs。P/E 3000、5000 对整表线性缩放和平移。逐 WL 值均为估计，各表取整到 1 ns 后保持图示均值。

### 逐 WL 和 TLC 页类型的 LDPC 读延迟

在运行配置中设置 `Read_Temperature_Condition` 可选择读延迟工况。PT 是编程温度，RT 是读取温度。系数 CSV 中两者各有 −25、0、55、85 °C 四个取值。以下是批量回放的两个工况。

| 工况 | `Read_Temperature_Condition` | 写入温度 | 读取温度 |
| --- | --- | ---: | ---: |
| 低写高读（默认） | `PT-25_RT85` | −25 °C | 85 °C |
| 高写低读 | `PT85_RT-25` | 85 °C | −25 °C |

块内 `PageID / 3`（整数除法）得到 WL 编号，`PageID % 3` 的 0、1、2 分别取 LP、MP、UP。多 Plane 同时读取时，阵列耗时取所访问各页中的最大值。PACS-Fine 对已知物理地址的读等待使用逐 WL 插值，PACS-Avg 对所有读请求使用固定的平均阵列延迟。

每组数值逐项取自工作表“逐WL读延迟”的 N 列，以 ns 计，已包含该页的 LDPC 重试耗时，最高为 1,099,000 ns。MQSim 直接将其用作阵列读延迟，另计就绪信号和总线传输。例如 P/E 3000、WL87 的 LP、MP、UP 在低写高读时为 327、665、194 µs，在高写低读时为 85、870、870 µs。[源工作簿](../outputs/page39-default-read/第39页_逐WL_LDPC读延迟_七级封顶.xlsx)

### 运行示例

在 MQSim 目录编译后，将 `workload.xml` 的 `File_Path` 指向本地已归一化的 trace。以下示例使用文件名为 `1612_2.csv` 的 trace 运行 PACS-Fine。

```bash
make
mkdir -p 1612_2
./MQSim -i configs/wl178/pacs-fine.xml -w workload.xml
```

本轮双温度实验读取 `sortedTrace`、`24hour_200G`、`trace/2024`，排除 YCSB。每条可回放的 trace 均运行两种 PACS 策略及 1×、0.5×、0.2×、0.1×、0.05×、0.01× 六个到达间隔倍率。批跑按 SHA-256 和时间单位合并重复输入，并将别名和空文件写入清单。在 MQSim 目录运行以下命令可开始或恢复本轮实验。

```bash
python3 -B experiments/run_wl178_traces.py --jobs 12
```

结果目录为 `outputs/wl178-pacs-avg-fine-seed321-all-traces`。`progress.json` 记录已验证的组数，`latency-summary.csv` 汇总读写均值、P99 和 P99.9（ms）。每组的 `cases/<trace>/<倍率>x/<温度>/<策略>/` 留存原始结果 XML 压缩档、运行日志和精确统计，单一读写类型的 trace 在另一类型的指标列留空。

历史三目录配对批跑使用冻结的模拟器，固定按 P/E 300 的 178 项表回放。脚本使用同目录下的 [P/E 300 配置快照](outputs/mqsim-soml-read-pe300-invalid90-all-traces/wl178-pe300)，沿用原设备 XML 的 SHA-256 和历史结果清单。其默认输出目录为 `mqsim-soml-read-pe300-wl178-invalid90-all-traces`。

```bash
python3 outputs/mqsim-soml-read-pe300-invalid90-all-traces/run_all.py --profile wl178
```

| 策略 | `PACS_Enabled` | `QSTR_MED_Enabled` | `LEPA_Enabled` |
| --- | --- | --- | --- |
| Baseline | false | false | false |
| PACS | true | false | false |
| QSTR-MED（PV Check） | false | true | false |
| LEPA | false | false | true |

在 MQSim 目录下运行。默认工作负载使用时间戳已归一化的 `1612_2`。

```bash
make
mkdir -p 1612_2
./MQSim -i ssdconfig.xml -w workload.xml
```

每组策略可在独立的工作目录运行。MQSim 将 XML 和采样文件写入当前目录，采样子目录以 trace 文件名去掉扩展名后命名。

QSTR-MED 和 LEPA 使用当前的 `PAGE_LEVEL`、`CWDP` 和 `PRIORITY_OUT_OF_ORDER` 配置。

## 同通道优先的逐页贪心 PACS

当前 WL178 的 PACS-Avg 和 PACS-Fine 将 `PACS_Request_Level_Enabled` 设为 `false`。每个主机写页按到达地址映射的顺序选址。PACS 根据通道和 Die 的预计就绪时间、关联读、传输时间和编程时间比较可写候选。每页完成地址映射后，其预计传输与阵列耗时计入同批次后续页的评分。Avg 使用平均介质延迟，Fine 使用候选物理页的细粒度介质延迟。

每页优先在 CWDP 原通道内选择预计完成时间最短的可写地址，保留原 DieID，允许更换 Chip 和 Plane。预计时间并列时优先 CWDP 原地址。启用 `PACS_Cross_Channel_Enabled` 后，另行比较其他通道的可写候选。只有跨通道方案更快且满足 `T_local − T_remote ≥ β × tPROG_local` 时才跨通道。这里的 `tPROG_local` 是最佳同通道候选的预计编程时延，`PACS_Cross_Channel_Gain_Beta` 默认为 0.5。若同通道无可写候选，允许直接使用可写的跨通道地址。

结果 XML 中的 `Write_Allocation_Mode` 为 `PAGE_GREEDY`，并记录 `Cross_Channel_Enabled` 和启用时的 `Gain_Beta`。历史上无同通道优先和收益门槛的结果标记为 `GLOBAL_PAGE_GREEDY`。

## PACS-Fine-Space

在逐页贪心 PACS-Fine 的基础上，沿用 LB-Fine-Space 的动态空间惩罚。对每个合法候选 Plane \(p\) 计算

\[
C_p = \hat T_p^{\mathrm{Fine}} + \lambda \bar t_{\mathrm{PROG}}
       \max(0,1-F_p/F_{\mathrm{safe}}).
\]

\(\hat T_p^{\mathrm{Fine}}\) 沿用 PACS-Fine 的预计完成时间，包含通道、Die 和数据就绪时间、传输及候选页编程延迟。\(F_p\) 是该 Plane 的当前空闲块数。仅在低于安全阈值时增加代价。空间惩罚只影响选址，不计入实际介质耗时或后续页的预计排队时间。GC 限写规则保持不变。

分别在同通道和其他通道内最小化 \(C_p\)。有同通道可写候选时，只有 `C_remote < C_local` 且 `C_local − C_remote ≥ β × tPROG_local` 才跨通道。β 沿用 0.5，门槛使用同通道最优候选未加惩罚的预计编程延迟。无同通道可写候选时，可直接选择允许的跨通道候选。

使用 `configs/wl178/pacs-fine.xml` 的逐页自适应配置，保持 `PACS_Enabled=true`、`PACS_Request_Level_Enabled=false`、`PACS_Cross_Channel_Adaptive_Enabled=true`、`PACS_Use_Average_Latency=false`，在 `Device_Parameter_Set` 中增加以下设置。

```xml
<PACS_Fine_Space_Enabled>true</PACS_Fine_Space_Enabled>
<PACS_Space_Lambda>1</PACS_Space_Lambda>
<PACS_Space_Safe_Blocks>100</PACS_Space_Safe_Blocks>
```

默认关闭该策略。启用后，λ 默认为 1，须为非负有限值，设为 0 时选址等同 PACS-Fine。安全阈值默认为 100 个块，须高于 GC 触发阈值且不超过每个 Plane 的块数。当前 WL178 配置下有效范围为 72 至 1437，惩罚使用的平均编程延迟为 1,453,913 ns。

在 MQSim 目录执行以下命令可复现三条 trace 的对照实验。更换参数时使用新的输出目录。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 \
  --trace Ali_24h_11 --trace 1612_1 --trace 14 --factors 1 \
  --policies pacs-fine pacs-fine-space --jobs 6 \
  --pacs-space-lambda 1 --pacs-space-safe-blocks 100 \
  --output ../outputs/wl178-pacs-fine-space-check
```

`pacs-space-summary.csv` 汇总各用例的 Plane 写入 JFI、GC、延迟和空间参数。`pacs-plane-stats.csv` 记录各 Plane 的主机写入、GC、延迟磨损均衡搬移页数及空闲块统计。`metrics.json` 的 `pacs_planes` 保存 Plane 明细。`pacs` 中的 `Plane_Candidates_Evaluated` 和 `Under_Threshold_Candidates` 分别累计评估的合法候选数和低于安全阈值的候选数。`Space_Changed_Selections` 统计在同一设备状态下，加惩罚后与不加惩罚时最终选址不同的页数，两次判断各自应用跨通道门槛。

## 请求级 PACS

在 `Device_Parameter_Set` 中开启以下选项可使用跨通道的混合分配。

```xml
<PACS_Enabled>true</PACS_Enabled>
<PACS_Request_Level_Enabled>true</PACS_Request_Level_Enabled>
<PACS_Cross_Channel_Enabled>true</PACS_Cross_Channel_Enabled>
```

每笔跨页写先生成同通道放置方案。对该方案中预计最晚完成的一页，尝试将它放到其他通道的可写候选上，再用同一个模型估算整笔请求的完工时间。只有整笔请求预计缩短的时间达到该页在同通道方案中的预计编程时延，才采用跨通道方案。每笔请求最多跨通道重定向一页。

请求级模式中，`PACS_Cross_Channel_Enabled` 默认为 `false`。启用时，结果 XML 中的 `Cross_Channel_Multipage_Write_Requests` 记录实际提交了跨通道选址的请求数。

### 自适应关键页

在混合分配的配置上加上这三项可运行自适应模式。搜索预算表示每笔请求最多预测的跨通道组合数。

```xml
<PACS_Cross_Channel_Adaptive_Enabled>true</PACS_Cross_Channel_Adaptive_Enabled>
<PACS_Cross_Channel_Gain_Beta>0.5</PACS_Cross_Channel_Gain_Beta>
<PACS_Cross_Channel_Search_Budget>256</PACS_Cross_Channel_Search_Budget>
```

单页写和跨页写都使用请求级预测。先在原通道搜索各个可写 Plane，预计整笔请求能提前完成时才调整地址。以 β 乘以同通道方案中最晚完成页的预计编程时延作为最低收益门槛 θ，把超过目标时间 `T_local - θ` 的页纳入联合搜索。β 为 0 时从并列最晚的页开始搜索。每个关键页可沿用原方案，也可尝试该 I/O 流在其他通道上可用的 Chip、Die 和可写 Plane。目标地址允许使用不同的 DieID。整笔请求预计完成时间缩短且收益达到 θ 时才采用跨通道方案。预计完成时间相同时优先选跨通道页数较少的方案。

可用 `PACS_Cross_Channel_Screening_Beta` 为关键页筛选设置独立系数。显式配置后，筛选目标为 `T_local - Screening_Beta × tPROG_critical`，并列最晚的页始终纳入搜索。省略时筛选系数沿用收益门槛的 β。

自适应模式从 `Wordline_Program_Latencies` 或目标块擦除次数对应的 `Wordline_Program_Latencies_By_PE` 档取 tPROG，TLC 按预计写入的物理 `PageID / 3` 查表。缺少 WL 表时取配置的页类型编程时延。候选 Plane 使用各自的写前沿，按同请求内的分配顺序推进 PageID。候选页允许不同 TLC 页类型。同一 Die 上的各 Plane 共用 Die 就绪时间。预测逐页累加排队写入各自的 tPROG，并计入在途操作的剩余时间、读擦负载、通道传输和部分页覆盖写的读依赖。结果 XML 中自适应模式的 `Program_Latency_Source` 为 `CONFIGURED`，在线编程样本数为 0。

结果 XML 的 `Adaptive_Search` 记录跨页写的关键页数分布、组合预测次数分布和预算耗尽次数。`Single_Page_Cross_Channel_Writes` 记录单页写的跨通道次数。`Single_Page_Cross_Plane_Writes` 和 `Cross_Plane_Multipage_Write_Pages` 分别记录单页写和跨页写中 Plane ID 相对 CWDP 初始地址发生变化的页数。预测误差取预计时长减去从分配决策到最后一个 NAND program 完成的实际时长。统计样本为按所选地址完成分配的跨页写请求。

### WL 感知消融

在自适应模式中启用 `PACS_Use_Average_Latency` 可运行 PACS-Avg。排队、在途和候选操作的预测均使用同一对固定阵列延迟。四个 P/E 采样节点等权取平均，写延迟覆盖全部 WL，读延迟覆盖全部 WL、页类型和温度对，读样本先裁剪至 85–1099 µs。当前系数的均值取整为读 102,961 ns、写 1,453,913 ns，记录在结果 XML 的 `Average_Read_Latency_ns` 和 `Average_Program_Latency_ns` 中。PACS-Avg 与 PACS-Fine 使用同一逐 WL NAND 执行模型。

启用 `PACS_WL_Decision_Stats` 后，在主策略分配前，对同一资源状态比较 CWDP、PACS-Avg 和 PACS-Fine。两个优化器的物理候选池、β 和搜索预算一致。关键页集合和搜索顺序按各自的预测时间计算。以 Plane 和该 Plane 内的写入序号比较页的目标位置，可识别同一 Plane 上因请求内前序页改址而改变的目标页。结果 XML 的 `WL_Decision_Stats` 分别记录单页和跨页请求、与实际选址一致的计划数、五类选址结果、改变页数分布和同 Die 改 Plane 数。

候选差值按 CWDP 的请求内前序分配推进写前沿。每页在所有可写的候选地址上计算最大值减最小值。编程差来自候选物理页的逐 WL tPROG，负载差来自候选 Channel 和 Die 就绪时间两者的较晚值。两种差值均用上界包含的直方图区间。已评估的跨通道方案有正收益且收益低于门槛时计为 `Rejected_By_Beta`。整笔请求的反事实收益用同一逐 WL 模型重估三种方案的完工时间。对单页改址进一步拆分编程时间差和开始编程前的时间差。

### 读并行性感知选址

在自适应模式中设置 `PACS_Read_Parallelism_Weight` 控制读代价权重 λ，默认 0。启用后，同通道搜索和跨通道联合搜索都用 `T_write + λ × C_read` 排序。跨通道方案仍须满足 β 对实际预测写入收益的门槛。

按 I/O 流的 CWDP 条带对 LPA 分组，每组覆盖该流可用 Die 数量的连续页。对写请求涉及的每组，合计候选目标页和仍有效的已映射邻页，以 LPA 邻接近似未来的合读范围。每组读代价取最忙 Die 的页数乘配置的平均阵列读时延，加上最忙 Channel 的页数乘整页读命令和数据传输时延。`C_read` 取涉及条带的平均值，单位为纳秒。结果 XML 的 `PACS/Read_Parallelism` 给出 CWDP 和所选方案在同一快照下的预测读代价及增减次数。

启用 `Workload_Intensity_Stats_Enabled` 后，各策略均报告 `Workload_Intensity/Read_Performance`。读排队时间从主机读页事务提交 TSU 算至 NAND 命令派发，Program 重叠时间取其中目标 Die 正在执行 Program 阵列操作的时长。跨页读用已完成请求实际访问的 `(Channel, Chip, Die)` 去重，Die 冲突率以至少两页落在同一 Die 的跨页 NAND 读请求为分子。报告还包括各 Channel 的实际总线繁忙时间，以及各 Die 的整轮 NAND 利用率和平均队列深度的标准差。

批跑使用 P/E 300 的 256 个 WL 时延和单 Die SOML Read 配置。全量清单中的 16 条 trace 以 1× 回放，比较 Baseline、PACS-NoWL、PACS-Full、Read-aware PACS-Full（λ=1）。每 Chip 1 个 Die，每 Plane 1,437 块，I/O 流使用 DieID 0。结果写入 `outputs/mqsim-soml-read-pe300-read-parallelism-single-die`。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_experiment.py --jobs 8
```

全倍率批跑复用已校验的 1× 结果，并按同一配置回放 5×、10×、50×、100×、1000× 和 10000×。汇总写入 `outputs/mqsim-soml-read-pe300-read-parallelism-single-die-seven-factors`。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_all_factors.py --jobs 16
```

### 读写干扰感知选址

设置 `PACS_Read_Write_Interference_Weight` 后，Adaptive PACS 在写完工时间和读并行性代价之外，加权计入候选 Program 可能造成的读等待。权重默认为 0。每个物理 Die 在主机读页进入 TSU 时更新读活动，活动按 10 ms 的时间常数指数衰减。对计划中的每次 Program，以预计开始时的读活动估计其执行区间内新到读页的剩余 Program 等待时间。计划的干扰代价为这些期望等待时间之和。跨通道选址沿用原 β 写收益门槛。结果 XML 的 `PACS/Read_Write_Interference` 记录预测代价和观测读页数。

单 Die 的七倍率实验将该权重和读并行性权重均设为 1。只补跑新的 Interference-aware PACS-Full，复用相同 trace 和倍率下的 LEPA、PACS-Full 与 Read-aware PACS-Full 作为对照。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_interference.py --jobs 16
```

### 物理无效页预填充

启用 `Enabled_Preconditioning` 并设置 `Preconditioning_Invalid_Physical_Page_Percentage`，可按每 Plane 的物理页数预填充无效页。目标页数向下取整。填充更新物理分配状态和无效位图，回放前记录实际页数和空闲块数。报告中的 GC、擦除和编程放大从回放开始计数。默认 0 沿用按逻辑容量计算的原预处理流程。

90% 预填充实验在 P/E 300 单 Die 配置下以 1× 回放 16 条 trace，对比 LEPA 和普通 PACS-Full。PACS 只启用负载均衡和逐 WL 编程延迟预测，读并行性和读写干扰权重均为 0。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_invalid_prefill.py --jobs 12
```

在同一 90% 无效页配置下，可将请求间隔压缩为 0.5×、0.2×、0.1×、0.05× 和 0.01×，对比 LEPA 与普通 PACS-Full。1× 使用已校验的结果。压缩后的时间戳按纳秒向下取整，同时间戳的请求保持源文件顺序。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_compressed_prefill.py --jobs 16
```

相同预填充状态下的 WL 消融只补跑 PACS-NoWL，覆盖 1× 和上述五个压缩倍率。脚本复用两种既有策略的结果，沿用原模拟器和逐 WL NAND 执行时延表，并逐组核对 PACS 的预测配置只切换了 `PACS_Use_Average_Program_Latency`。

```bash
python3 -B outputs/mqsim-soml-read-pe300-read-parallelism/run_compressed_nowl.py --jobs 16
```

### 负载强度实验

负载实验沿用无缓存的 16 KiB TLC 设备和逐 WL NAND 时延表。预处理仅将 trace 第一个字段变换为 `t0 + k × (t − t0)`，其中 `k` 为 1、2、5、10、20 或 50。相同时间戳和其余四列按原顺序复制。每个倍率回放 Baseline、LEPA、WL-aware LEPA、PACS-NoWL 和 PACS-Full。

实验配置启用 `Workload_Intensity_Stats_Enabled`。Die 利用率取 NAND 阵列执行时间占完整回放时间的比例。平均队列长度取 TSU 中等待派发的事务数的时间平均值。写排队时延从提交 TSU 算至派发 NAND 命令。候选 Die 空闲率及负载差在完整主机写请求进入 FTL 的地址分配前采样。各策略以当前请求在 CWDP 下涉及的 DieID 作为共同参照，并要求候选 Die 至少有一个可写 Plane。空闲条件为 Die 无活跃命令且队列为空，负载差取候选 Die 预计就绪时间的最大值减最小值。跨通道比例以实际置页相对 CWDP 的通道变化计算。WL 决策改变率取 PACS-Full 的同快照对照。

在 MQSim 目录可生成 trace 并回放该批实验。首次回放使用当前已编译的 MQSim，或以 `--simulator` 指定二进制。延迟样本按 gzip 无损保存，脚本用 `pigz` 压缩并校验。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/run_experiment.py --jobs 8
```

### 全部 16 条 trace 的长间隔回放

按全量 trace 清单回放 1×、100×、1000× 和 10000×，每条 trace 对比 Baseline、LEPA、WL-aware LEPA、PACS-NoWL 和 PACS-Full。使用上面负载实验的二进制和设备模板。沿用已验证的 20 组 1× 对照，其余组合使用相同的开环回放和统计配置。输出写入 `outputs/mqsim-soml-read-wl178-no-cache-intensity-all-traces`。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/run_all_traces.py --jobs 16
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/report_all_traces.py
```

### 七种请求间隔的全量对照

补跑 12 条 trace 在 5×、10× 和 50× 的 180 组，合并同配置归档中的 380 组。完整对照覆盖 16 条 trace、五种策略和 1×、5×、10×、50×、100×、1000×、10000×，共 560 组。图中按同一条 trace 和同一倍率的 Baseline 归一化。数据和图表位于 `outputs/mqsim-soml-read-wl178-no-cache-intensity-seven-factors`。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/run_missing_factors.py --jobs 16
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/report_missing_factors.py
```

### P/E 300 的七倍率对照

`Micron_B47R_TLC_40C_PE300_WL256.xlsx` 的 256 个标定值作为 `Wordline_Program_Latencies`。沿用七倍率实验的模拟器和 trace 文件，在同一设备配置下比较 Baseline、LEPA、PACS-NoWL 和 PACS-Full，共 448 组。报告以逐 trace 的同倍率 LEPA 延迟为分母，取相对变化的中位数。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/run_pe300.py --jobs 20
python3 -B outputs/mqsim-soml-read-wl178-no-cache-intensity/report_pe300.py
```

### 50× 门槛扫描与串行回放

门槛扫描使用 `1612_2`、`src2_2`、`hm_0` 和 `web_0` 的 50× trace。PACS-Full 的关键页筛选系数固定为 1，每笔请求的搜索预算为 256，跨通道接受门槛 β 取 0、0.05、0.1、0.25、0.5 和 1。β=1 的控制组逐样本核对上一轮 50× 实验。

串行回放在单个 trace 流上启用 `<Completion_Driven_Replay>true</Completion_Driven_Replay>`。首笔请求按 trace 的首个时间戳提交，随后在主机收到上一笔完成通知的同一仿真时刻提交下一笔。实验回放 Baseline、LEPA、WL-aware LEPA、PACS-NoWL 和 PACS-Full。两组 PACS 的筛选和接受系数均为 1。每组核对请求总数、最大在途请求数、结束时的未完成数以及完成到下次提交的最大间隔。

在 MQSim 目录执行以下命令，结果汇总至脚本所在目录的 `metrics.json`。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-beta-serial/run_experiments.py --jobs 8
```

QD1 补充实验在同一设备和相同 trace 序列上回放 PACS-Full，接受系数 β 取 0、0.05、0.1 和 0.25，关键页筛选系数为 1。与上面的 QD1 β=1 和 LEPA 结果对比。结果汇总到 `qd1-beta-sweep/metrics.json`。

```bash
python3 -B outputs/mqsim-soml-read-wl178-no-cache-beta-serial/run_qd1_beta_sweep.py --jobs 8
```

## QSTR-MED

主机写入和 GC 迁移各使用自己的块组。策略按块的字线编程时延总和，在每个 plane 的空闲块池中取最快或最慢的四个候选。它选出全组最快或最慢的参考块，再用字线签名的 Hamming 距离从每个其余 plane 选出成员。每层按四个连续逻辑 WL 构建签名，最快两项记为 0。块编程完成后更新签名，模拟器为未映射的读请求预置的页也按其配置时延记入。主机写使用快组，GC 迁移使用慢组。预处理先填充初始数据，前沿块续配时启用 QSTR-MED。MQSim 逐平面推进写入和 GC，先填满的 plane 可补配一个本地块。

在 `Flash_Parameter_Set` 中加入 `Block_Latency_Profile_File` 可以给单个物理块设定 NAND 时延。文件每行用空白分隔，地址从 0 开始，时延单位为 ns。行末可以用 `#` 引入注释。

```text
channel chip die plane block tBERS tPROG_WL0 tPROG_WL1 ... tPROG_WL177
```

每行给出块中所有 WL 的 tPROG，上例对应当前 178 WL 配置。文件中显式指定的块在所有 P/E 档位都使用该行时延。其余块使用各自擦除次数对应的 WL 表和 `Block_Erase_Latency`。相同 profile 文件可输入各策略以对齐 NAND 时延。

结果 XML 内的 `QSTR_MED` 记录快组、慢组、实际分配完毕的块组和签名统计。两个 `Extra_Superblock_*` 计数是按已组装块组计算的时延差总和。编程对每个 WL 取组内最大值减最小值再求和，擦除取组内最大值减最小值。

[Tseng 等，HPCA 2024，§V](https://doi.org/10.1109/HPCA57654.2024.00055)

## DLV

DLV 实现 Cui 等 §III 的写调度 HWS 和读调度 RRS。HWS 按 CWDP 确定目标 Plane。每个 Plane 的 IdleT 根据已派发的用户事务预留时间更新，最后一个事务完成时清空。快页可用性由当前强块写入位置和空闲强块池决定。共享 Die 的实际串行执行由 TSU 和 NAND 模型约束，IdleT 是调度估计值。

目标 Plane 全忙的请求仍参与最早完成时间比较。没有同 Plane 读冲突且目标全空闲的写优先使用普通页。其他写请求不限页数，先试用可用快页，再逐页尝试换回普通页，保留不会推迟整个请求完成的替换。同完成时间的写请求优先选择页数少的，再按队列顺序选择，以匹配图 7 中 W4 先于 W1 的例子。相同 Plane 读优先。读写截止时间从 NVMe 请求进入控制器起算，分别为 500 ms 和 5 s，到期的可调度请求按先入先出顺序派发。保留同 LPA 依赖和现有安全限制，目标 Plane 存在未完成的擦除操作（包括静态 WL）或暂停写入时跳过该写请求。

运行 `g++ -std=c++11 experiments/test_dlv_hws.cpp -o /tmp/test_dlv_hws && /tmp/test_dlv_hws` 可检查图 7 的初始评分、调度顺序、快慢页分配和最终 PMT。这是调度规则的单元测试。回放 XML 中 `HWS_Model=PLANE_IDLET` 标识新版，`Write_Queue_Wait_Total_ns` 和 `Read_Queue_Wait_Total_ns` 只统计 DLV 入队至派发的累计时间。大于四页的快页计数按计划统计，全忙写派发计数含截止时间派发。

RRS 用擦除后首个编程完成的时间戳估计保留年龄，预填充数据从仿真时刻 0 起计龄。控制器按普通块、以普通速度写入的强块和快写强块维护感测级数表。需要额外感测级数时，读完成后更新对应的起始年龄。每 100 次成功读取将已降低的门槛向初值恢复一天。

WL178 的实测系数提供基础读写时延。DLV 的逐块强度和保留年龄效应为仿真输入。每个 Plane 用设备种子抽取 25% 的块作为强块，独立于初始 P/E 抽样。快写将该页的阵列编程时间乘以论文表 I 的 `867/1300`，并在读取时增加一档模拟感测需求。RRS 以 90 µs 为感测轮次计量单位，依据原读时延与块年龄估计所需级数，最多七级。跳过一次失败尝试节省该轮一半的估计开销。当前实现使用 CWDP 页映射、无设备数据缓存、单平面指令和 `PRIORITY_OUT_OF_ORDER`。这些参数用于 WL178 下的 DLV 对照。参见 [Cui 等，TCAD 2018，§III–IV](https://doi.org/10.1109/TCAD.2017.2766156)。

批跑脚本用 `--policies` 选择参与对照的策略。下面从 MQSim 目录运行三组固温下的单条 trace 示例。

```bash
make -j6
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 \
  --policies baseline pacs-fine dlv --trace hm_0 --jobs 3
```

单独运行可在设备 XML 中启用 `DLV_Enabled`，关闭 PACS、LEPA 和 QSTR-MED，移除 `Device_Parameter_Set` 下的 PACS 分配选项。`PACS_EXACT_PE` 的系数路径位于 `Flash_Parameter_Set`。结果 XML 的 `DLV` 节点记录重排请求数、按截止时间派发的请求数、快写页数、感测表更新数及跳过的感测尝试。回放脚本检查读写请求全部完成，并将计数保存到 `metrics.json`。

### DLV-GCOnly 消融实验

默认 `dlv` 保留上述限制。选择 `dlv-gconly` 会同时启用 `DLV_Enabled` 和 `DLV_GC_Only`。只有目标 Plane 上的全部待擦除块都标记为静态 WL，才允许在擦除完成之前派发写请求。普通 GC、空间限写、LPA 锁及读写依赖仍会阻塞整笔请求。静态 WL 照常运行，实际执行仍由 TSU 和 NAND 模型仲裁。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature --fixed-pairs PT0_RT0 \
  --trace-at Ali_24h_198 0.01 --policies dlv-gconly dlv --jobs 2 --output outputs/dlv-gconly-paired
```

`Writes_Dispatched_During_WL` 按写请求计数，涉及多个 WL Plane 也只计一次。两种策略均按上次调度扫描时首个未通过的检查，将写请求在 DLV 队列内的时间分至 `Write_Wait_{LPA,Space,GC,WL,Eligible}_ns`。先检查请求间 LPA 依赖，再按页顺序检查映射锁、空间限写和擦除类型。Eligible 包含已满足条件但等待调度的时间。五项之和必须等于 `Write_Queue_Wait_Total_ns`。WL 项只表示该策略直接阻止派发的时间，不包括 WL 引起的 LPA 锁、资源争用及间接积压。

#### NVMe DLV-GCOnly 诊断

NVMe 下的 `dlv-gconly` 自动记录 `DLV/Diagnostics`，不注册额外仿真事件。按流和命令 ID 将每笔写的主机响应时间拆为提交至开始取命令（含门铃传输）、取命令至 DLV 入队、DLV 等待、派发至设备完成、设备完成至主机收取通知。SQ 深度按所有读写统计，时间加权均值等于深度积分除以观测时长。

LPA 等待按在途依赖、较早排队请求、映射锁的优先级互斥归因。部分阻塞指某次 LPA 阻塞时至少一页无上述依赖，按写请求去重，不能据此断定该页必然通过空间和 GC 检查。资源释放延迟按队列非空时的 LPA 在途计数清零、移除映射锁、擦除后恢复服务通知分别记录到下一次调度扫描的间隔，不计入请求延迟分段。

运行 `python3 -B experiments/dlv_diagnostics.py CASE --reference OLD_CASE --output diagnostics.csv` 可校验计时守恒、队列清空和基线一致性。CASE 为含 metrics.json 和 result.xml.gz 的单用例目录，无历史基线时省略 --reference。

### DLV-LB 动态选址与分批派发

`dlv-lb` 是在 DLV-GCOnly 上增加的实验扩展。原论文对照仍使用 `dlv`。新模式同时开启 `DLV_Enabled`、`DLV_GC_Only`、`DLV_Load_Balancing`，沿用 DLV 强块比例、快慢编程、读模型、HWS 截止时间和 GC 限写。

每个写入页在所属流的合法 Plane 中选择预计最早可用的 Die。预计时间包含 PHY 已排队和在途工作，以及同批先前页的普通编程时间估计。并列时依次优先空闲块多的 Plane、原 CWDP Die 和原 Plane 编号。HWS 对选中的地址进行快慢页选择，FTL 使用相同的 Plane。

若请求中只有部分页存在 LPA 依赖或映射锁，先派发其余页。已派发的页由在途表保护，未派发的页继续阻挡后续冲突访问。主机仍等原请求全部页完成。读请求保持整笔派发。

结果中 `Redirected_Write_Pages` 统计偏离 CWDP 的页数，`Partial_Write_Batches` 统计非末批派发次数。请求级队列等待截至最后一批派发。分批派发时，HWS 在各批次内选快慢页。复现实验可在 MQSim 目录执行

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature --fixed-pairs PT0_RT0 \
  --trace-at Ali_24h_198 0.01 --policies dlv-lb lb-avg --jobs 2 --output outputs/dlv-lb-paired
```

## HsaP

HsaP 按 Zhou 等 §V 实现混合静态分配、Plane 重分配和数据重写。进入 FTL 的在途主机写请求低于 32 时使用 CWDP。达到阈值后，每笔写请求按在线权重选择一次 CWDP 或 PCWD。每 10 ms 用式 (5) 比较混合分配阶段两种策略的请求内平均等待时间，并按采样的总 I/O 深度归一化。差异超过 5% 时按算法 2 的奖励更新权重。初始 CWDP 概率设为 0.5，学习率设为 0.1，每次更新后衰减 2%。CWDP 获奖分支按正文指定的方向，用两种策略互补的概率归一化。[Zhou 等，TPDS 2024，§V](https://doi.org/10.1109/TPDS.2024.3407367)

同一笔写覆盖一个 Die 的所有 Plane 且各页可立即分配时，先从独立的对齐写指针分配相同页偏移，再发出多平面 NAND Program。其它页在各自目标 Plane 的常规写指针分配。读队列中同 Die、同页偏移、不同 Plane 的读页可合成多平面 Read。

PCWD 写请求在第一次后续读取时记录时间戳，此后读取按式 (6) 以 0.8 权重更新读间隔的移动平均。平均间隔在设定窗口内时，控制器按 CWDP 低优先级重写。重写经过 NAND 读和编程，编程完成后换绑逻辑地址。请求中的数据被覆盖时清除相应的寿命记录。默认重写窗口为 10–1000 秒，可在设备 XML 中用 `HsaP_Rewrite_Min_ns`、`HsaP_Rewrite_Max_ns` 调整。论文的 TenCloud 实验可将下限设为 `100000000000` ns。队列阈值可用 `HsaP_HIL_Threshold` 调整。

从 MQSim 目录运行以下命令，使用 WL178 的几何、`PACS_EXACT_PE` 介质模型、seed 321 随机初始 P/E 和 90% 物理占用率。

```bash
make -j6
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 \
  --policies baseline pacs-fine hsap --trace 1707_4 --jobs 3
```

手工配置时启用 `HsaP_Enabled`，关闭 PACS、LEPA、QSTR-MED、DLV 及各自附属选项。设备使用 `PAGE_LEVEL`、`CWDP`、`PRIORITY_OUT_OF_ORDER`，`Independent_Wordline_Multiplane=false`、`CMD_Suspension_Support=NONE` 和 `Device_Level_Data_Caching_Mode=TURNED_OFF`。结果 XML 中的 `HsaP` 节点记录策略选择次数、权重更新、多平面命令及重写页数，WL178 回放将这些指标写入 `metrics.json`。

## LB

LB、LB-Avg、LB-Fine、LB-Fine-Space 和 LB-Fine-Space-R 逐页为主机数据写入和缓存写回选址。这五种策略均遍历所属流的全部可写 Plane，每个 Plane 当前数据写指针指向的物理页是一个候选位置。WL178 默认配置有 4 个通道，每个通道 2 个芯片，每个芯片 1 个 Die，每个 Die 2 个 Plane，每页最多评估 16 个候选位置。

LB（Queue-length-aware Dynamic Address Allocation）按候选 Plane 所属 Die 的待派发 NAND 事务数评分，读、写和擦除各计一个事务，同批中已选址的事务也计入。同一 Die 的 Plane 共享队列，LB 和 LB-Avg 给这些 Plane 相同的分数。五种策略都在同分时优先选择 CWDP 对应的 Die，在同一 Die 内优先选择 CWDP 对应的 Plane 编号。所有候选 Plane 都受 GC 限写时，写入进入 FTL 的等待流程。

结果 XML 和 `metrics.json` 的 `lb.Plane_Candidates_Evaluated` 记录累计评估的可写 Plane 数。用它除以 `lb.Write_Pages` 可得到每个写入页平均评估的候选数。旧批次没有这一字段。

WL178 回放用 `--policies lb` 选择 LB，可用 `--policies baseline lb pacs-avg pacs-fine` 生成四种对照配置。手工配置使用 `PAGE_LEVEL`、`CWDP` 和 `LB_Enabled=true`，同时禁用其他地址分配策略。`metrics.json` 的 `lb` 字段记录经 LB 选址的写入页数，以及与 CWDP 选择不同 die 的页数。

## LB-Avg

LB-Avg 选择下式最小的可写 Plane。其中 \(p\) 是候选页，\(d\) 是该页所属的 Die，每项的单位是纳秒。

\[
C_{\mathrm{avg}}(d,p)
 = N_{r,d}\,\bar t_{\mathrm{read}}
 + (N_{w,d}+1)\,\bar t_{\mathrm{prog}}
 + N_{e,d}\,t_{\mathrm{erase}}.
\]

计数包括等待派发的读、写、擦除事务和本批次已映射的事务。部分覆盖写的关联读计入旧页所在的 Die。加一代表当前候选页，在 WL178 下对所有候选增加相同的编程耗时。代价相同时优先选择 CWDP 对应的 Die，选定 Die 内优先使用 CWDP 对应的可写 Plane。选址不计通道传输时间和在途命令剩余时间，也不设跨通道收益门槛。

读写预测复用 PACS-Avg 的固定阵列均值，当前 WL178 系数给出读 102,961 ns、编程 1,453,913 ns。芯片接口在均值上加就绪信号延迟，当前读为 20 ns、编程为 0 ns。擦除使用配置的标称值，当前为 10 ms。实际 NAND 执行与 LB-Fine 共用逐页介质模型。结果 XML 的 `LB` 节点记录均值，回放脚本据系数独立核对并写入 `metrics.json` 的 `average_read_latency_ns` 和 `average_program_latency_ns`。

运行时使用 `--policies lb-avg`。手工配置时设置 `LB_Enabled=true`、`LB_Avg_Enabled=true`，关闭 `LB_Fine_Enabled` 及其他地址分配策略。

## LB-Fine

LB-Fine 对每个主机写入页或缓存写回页，遍历所属流中所有可写的 Die 和 Plane。候选页是该 Plane 当前数据写指针指向的物理页。用纳秒为单位计算以下代价，选择代价最小的页。

\[
C(d,p) = \sum_{r\in R_d} t_{\mathrm{read}}(r)
       + \sum_{w\in W_d} t_{\mathrm{prog}}(w)
       + \sum_{e\in E_d} t_{\mathrm{erase}}(e)
       + t_{\mathrm{prog}}(p).
\]

前三项包括 Die 上等待派发的事务和本批次中已映射、尚未提交的页。部分覆盖写产生的关联读计入旧页所在的 Die。事务派发时，从队列中扣除其耗时。最后一项只计一次候选页的编程延迟。WL178 使用与 PACS-Fine 相同的介质模型，按物理页的 WL 和块 P/E 估计编程时间，读取还考虑页类型、编程温度和读取温度。擦除采用块的配置延迟，WL178 默认 10 ms。

队列较长的 Die 也可以胜出。代价相同时优先 CWDP 对应的 Die，同一 Die 内优先 CWDP 对应的 Plane。GC 限写的 Plane 跳过，所有 Plane 均限写时沿用原有等待流程。该策略不计通道传输时间、在途命令剩余时间，也不设同通道优先或跨通道收益门槛。

在 MQSim 目录中可对同一条 trace 运行三种 LB 策略。

```bash
python3 experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --factors 1 0.01 \
  --policies lb lb-avg lb-fine --trace 1707_4 --jobs 3
```

回放脚本为选中的策略分别生成 XML。手工配置 LB-Fine 时设置 `LB_Enabled=true` 和 `LB_Fine_Enabled=true`，关闭 `LB_Avg_Enabled` 及其他分配策略。只启用 `LB_Enabled` 时保持普通 LB。结果 XML 的 `LB/Policy` 标识策略。LB-Avg 和 LB-Fine 的 `metrics.json` 中，`lb.Longer_Queue_Selections` 统计所选 Die 的队列长度严格大于当时最短可写队列的写页数。

## LB-Fine-Space

在 LB-Fine 的逐页评分上增加空间压力项，候选范围、GC 限写和同分规则保持一致。

\[
 C_{\mathrm{space}}(d,p) = C_{\mathrm{fine}}(d,p)
 + \lambda\,\bar t_{\mathrm{prog}}\,
 \max\left(0, 1-\frac{F_p}{F_{\mathrm{safe}}}\right).
\]

\(F_p\) 取当前候选 Plane 的空闲块池大小。达到安全阈值时惩罚为零，低于阈值后每少一个空闲块增加 \(\lambda\bar t_{\mathrm{prog}}/F_{\mathrm{safe}}\) 纳秒。惩罚只用于当次选址。后续页看到的批内负载及队列耗时仍按细粒度介质延迟计算。WL178 使用 LB-Avg 的平均编程耗时 1,453,913 ns 作为惩罚尺度。

在 MQSim 目录中可运行以下对照实验。

```
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --factors 1 \
  --policies lb-fine lb-fine-space --lb-space-lambda 1 --lb-space-safe-blocks 100 \
  --trace 14 --trace 1612_1 --trace Ali_24h_11 --jobs 6
```

手工配置时开启 `LB_Enabled`、`LB_Fine_Enabled` 和 `LB_Fine_Space_Enabled`。`LB_Space_Lambda` 默认为 1，允许有限非负数，取 0 时复现 LB-Fine。`LB_Space_Safe_Blocks` 默认为 100，须大于实际 GC 触发门槛且不超过每个 Plane 的块数。当前 WL178 每个 Plane 有 1,437 块，空闲块少于 71 时触发 GC。扫描不同参数时请用 `--output` 分别指定输出目录。

- `lb-space-summary.csv` 按用例列出 16 个 Plane 的主机写入 JFI、整盘 GC 和搬移开销及平均写延迟。无主机写或无 GC 时，对应比值留空。
- `Under_Threshold_Candidates` 是低于阈值的可写候选累计数。`Space_Changed_Selections` 统计在相同队列和写指针状态下，加入惩罚后改变选址的页数。两个独立回放的状态可能随写入逐渐分化。
- `lb-plane-stats.csv` 每个 Plane 一行，对应结果 XML 的 `LB_Plane_Stats/Plane` 和 `metrics.json` 的 `lb_planes`。主机写页含用户写和缓存写回，排除预填充及 GC。空闲块统计从预填充结束开始，按每次空闲块池变化计算最小值和时间加权均值。
- 延后执行的静态磨损均衡搬移单列为 `Deferred_WL_Moved_Pages`，计入磨损均衡总量。历史版本将这部分计入 GC。对照旧版 GC 搬移页数时，把新版的 `gc_moved_pages` 与 `deferred_wl_moved_pages` 相加。该统计修正适用于所有策略，不改变调度。

编译后运行 `python3 -B experiments/test_lb_fine.py`，检查候选数、空间充足和紧张场景、零权重与统计开关。

## LB-Fine-Space-R

在 LB-Fine-Space 的基础上增加候选 Die 的在途剩余时间。对每个写页，仍在全部可写 Plane 中逐页贪心选址，沿用 CWDP 同分规则与 GC 限写检查。

\[
C_R(d,p)=C_{\mathrm{space}}(d,p)+R_d,\qquad
R_d=\max(0,\hat T^{\mathrm{finish}}_d-T_{\mathrm{now}}).
\]

事务下发后从队列统计中移除。预测结束时间取该命令已安排的传输结束时刻加上配置模型预测的阵列执行时间。多 Plane 命令取最慢页的耗时，动态温度场景在阵列启动时按当前温度更新预测。收到就绪信号后清零。普通读的数据回传、后续排队命令的总线竞争不加入此项。预估值只影响选址，不更改仿真事件时间，也不重复加入批内负载。

若启用挂起，挂起期间冻结原命令的剩余工作，和当前在途命令的剩余时间相加，恢复时重新计时。Copyback 读阶段还计入随后编程的预计耗时。当前 WL178 配置关闭挂起与 Copyback。

手工配置在 LB-Fine-Space 的三个开关基础上增加 `LB_Fine_Space_R_Enabled=true`，默认关闭。空间参数沿用 `--lb-space-lambda` 和 `--lb-space-safe-blocks`。λ 设为 0 时保留在途剩余时间。R 版不启用 PACS、跨通道收益门槛或请求级联合选址。

结果 XML 的 `LB` 节点、`metrics.json` 的 `lb` 字段和 `lb-space-summary.csv` 提供以下统计。比较均在同一队列和写指针快照上完成。

- `In_Flight_Candidates` 统计剩余时间大于零的可写 Plane 候选次数。同一 Die 上两个合法 Plane 分别计数。
- `Remaining_Changed_Selections` 统计保留空间压力项、仅去掉剩余时间项时，目标地址会改变的写页数。
- `Space_Changed_Selections` 统计保留剩余时间项、仅去掉空间压力项时，目标地址会改变的写页数。

在 MQSim 目录运行三种策略的固定温度对照实验。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 \
  --trace Ali_24h_11 --trace 1612_1 --trace 14 --factors 1 \
  --policies lb-avg lb-fine-space lb-fine-space-r --jobs 6 \
  --output ../outputs/wl178-lb-fine-space-r-check
```

## LB-Fine-Space-Req

在 LB-Fine-Space-R 的基础上，使用 Beam Search 为同一主机写请求中的多个页联合选址。按事务原始顺序搜索，每层为每条保留路径尝试流内所有合法 Plane，从所有扩展结果中统一选出得分最低的 \(W\) 条路径。默认 \(W=4\)，最后一层取第一名，按原顺序提交。不使用同通道优先或跨通道收益门槛。

对前 \(k\) 个页，令 \(T_i\) 为第 \(i\) 页相对选址时刻的预计完成时间，\(P_i\) 为 LB-Fine-Space 的空间惩罚（已含权重）。当前实现采用

\[
J_k=\max_{1\le i\le k} T_i+\frac{1}{k}\sum_{i=1}^{k}P_i.
\]

使用平均惩罚使其量级不随页数线性增加。惩罚只用于排序。得分相同时依次比较最大完成时间、当前页完成时间、是否保留 CWDP 的 Die 和 Plane 编号，最后按父路径和候选枚举顺序确定结果。宽度 1 对这一评分逐层贪心，仍使用请求前缀的最大完成时间和平均空间惩罚，因此与 R 版逐页评分可能产生不同选择。

每条路径维护各 Die 的可用时间、各 Plane 的虚拟写指针及已消耗的空闲块数。Die 初值沿用 R 版的待派发介质耗时与在途剩余时间之和。部分覆盖写需要补读时，先将旧页的介质读取耗时加到源 Die 的可用时间上，得到补读完成时间 \(D_i\)。无需补读时 \(D_i=0\)。候选页的完成时间为 \(T_i=\max(D_i,T_{\mathrm{die}})+t_{\mathrm{PROG},i}\)，并用于更新目标 Die 的可用时间。同一 Die 上的补读只计一次。

搜索不额外预测通道等待、命令传输或数据传输耗时。物理层照常模拟传输，实际传输仍会影响后续请求看到的队列和在途状态。

单页写和缓存写回沿用 R 版。遇到重复 LPA、映射不可用、GC 锁或没有完整路径时，沿用原逐页选址和等待流程。逐页提交前再次检查可写性以及物理块、页号。计划失效时保留已提交的页，对剩余页使用 R 版。搜索本身不会分配真实页或累加逐页候选统计。

手工 XML 在 R 版上增加 `LB_Fine_Space_Req_Enabled=true`，可设置正整数 `LB_Beam_Width`，省略时为 4。WL178 命令行通过 `--policies lb-fine-space-req` 启用，沿用空间参数。以下命令在 MQSim 目录运行。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 \
  --trace Ali_24h_11 --trace 1612_1 --trace 14 --factors 1 \
  --policies lb-fine-space-r lb-fine-space-req --lb-beam-width 4 --jobs 6 \
  --output ../outputs/wl178-lb-fine-space-req-check
```

结果 XML、`metrics.json` 与 `lb-space-summary.csv` 中的 `Beam_Width` 为实际宽度。`Beam_Requests`、`Beam_Planned_Requests` 和 `Beam_Committed_Requests` 分别记录尝试规划、生成完整方案、完整按方案提交的多页写请求数。`Beam_Pages` 包括回退前按计划提交的页，`Beam_Expansions` 统计合法路径扩展次数。`Beam_Changed_Selections` 比较每个已采用的规划位置与同一已提交前缀下 R 版的贪心选择。`Space_Changed_Selections` 和 `Remaining_Changed_Selections` 仍是该逐页 R 版的对照统计，不能据此分离两项对整个搜索结果的影响。

## LB-Fine-Space-Req-RA

Req-RA（Read-Average）假设本次写入的多个页可能在未来一起读取。对每条路径，\(n_d^{(k)}\) 只统计前 \(k\) 个写页中落在 Die \(d\) 的页数。不同 Plane 只要属于同一 Die 就共享计数。每一层扩展候选页后，按下式排序并保留前 \(W\) 条路径。

\[
J_k=\max_{i\le k}T_i^W+\frac{1}{k}\sum_{i=1}^k P_i+
\alpha\,\bar t_{\mathrm{READ}}\max_d n_d^{(k)}.
\]

\(P_i\) 已包含空间权重 λ。每个候选只需比较当前最大页数和目标 Die 页数加一，保留路径后再更新计数。补读只影响当前写请求的时间。未来读代价只影响排序，不修改 Die 可用时间，也不引入通道传输预测。单页写、GC 限写、回退与 Req 一致。α 为 0 时沿用 Req 的分数和同分规则。

固定温度下，采用工作温度对应的 PT = RT 读系数，对所有 WL、页类型和 P/E 锚点取均值。当前 WL178 系数表下均为 85 μs，包括初始温度和工作温度不同的实验。动态温度及无固定温度模型的配置沿用设备的全局平均介质读延迟。

手工 XML 在 Req 的配置上增加 `LB_Fine_Space_Req_RA_Enabled=true`。`LB_Read_Alpha` 默认 1，必须是有限非负数。WL178 示例采用默认 Beam Width 4、λ 1 和安全阈值 100。测试其他权重时修改 `--lb-read-alpha` 并分别指定输出目录。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --trace 14 --factors 1 \
  --policies lb-fine-space-req lb-fine-space-req-ra --lb-read-alpha 1 \
  --output ../outputs/wl178-req-ra-b4-alpha1-check
```

`lb-space-summary.csv` 中的 `Read_Alpha` 和 `Future_Mean_Read_ns` 记录权重和平均读延迟。`Planned_Read_Peak_Sum` 为各完整写计划的最大单 Die 页数之和，除以 `Beam_Planned_Requests` 可得平均峰值，包含提交时发生回退的计划。

实际读冲突来自 `Workload_Intensity/Read_Performance`。`Multipage_Read_Die_Collision_Percent` 表示至少有两个 NAND 读页落在同一 Die 的多页读请求数除以多页 NAND 读请求总数，再乘 100。没有多页读请求或关闭负载统计时该比例留空。读写延迟见 `latency-summary.csv`。

## LB-Fine-Space-Req-RA-V2

V2 只改变 Req-RA 的未来读评分。对同一写请求的每个候选前缀，按物理 Die 统计已分配页数，计算同 Die 的无序页对数。令 \(P_i\) 为包含 λ 的空间惩罚，评分为

\[
J_k=\max_{i\le k} T_i^W+\frac{1}{k}\sum_{i=1}^k P_i
+\alpha\,\bar t_{\mathrm{READ}}\sum_d \frac{n_d^{(k)}(n_d^{(k)}-1)}{2}.
\]

当前路径已有 \(C\) 对冲突时，向 Die \(d\) 增加一页会得到 \(C+n_d\) 对。每层剪枝前按此值评分，保留路径后才更新计数。每次扩展的读项计算为 \(O(1)\)。例如，布局 [3,3,2] 和 [3,2,1,1,1] 的峰值均为 3，但分别产生 7 和 4 对冲突。该项只影响排序，不计入写入时钟或实际读取耗时。计数在每个写请求开始时清零，不考虑跨请求邻页，也不按页数归一化。大请求的惩罚可能随页数呈二次增长。

手工 XML 在 Req-RA 配置上增加 `LB_Fine_Space_Req_RA_V2_Enabled=true`。默认 Beam Width 为 4，α 为 1。α 为 0 时与 Req 同分、同序。原有补读介质延迟、在途剩余时间、空间惩罚、GC 限写和回退逻辑不变。以下命令用同一条 trace 对照两版 RA。

```bash
for alpha in 1 2 4; do
  python3 -B experiments/run_wl178_traces.py --fixed-temperature \
    --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --trace 1707_6 --factors 0.01 \
    --policies lb-fine-space-req-ra lb-fine-space-req-ra-v2 \
    --lb-beam-width 4 --lb-read-alpha "$alpha" --jobs 1 \
    --output "../outputs/wl178-req-ra-v2-check/alpha$alpha"
done
```

两版 RA 都在结果 XML、`metrics.json` 和 `lb-space-summary.csv` 中输出 `Planned_Read_Conflict_Pairs`。它累计每个完整写计划中最终入选路径的冲突对数，包含提交时回退的计划，不统计被剪枝路径。除以 `Beam_Planned_Requests` 可得每个计划的平均冲突对数。实际多页读请求的冲突率仍看 `Multipage_Read_Die_Collision_Percent`。

## LB-Fine-Space-Req-RA-V3

V3 按每个流内的 LPA 划分对齐的 8 页逻辑组，WL178 每组为 128 KiB。LPA 0–7 属于第一组，8–15 属于第二组。即使来自同一请求，跨组页之间也不计冲突。同一组内不同请求写入的页可以形成冲突。

对组 \(g=\lfloor\mathrm{LPA}/8\rfloor\) 和物理 Die \(d\)，令 \(r_{g,d}\) 为已有映射的邻页数，\(v_{g,d}^{(k)}\) 为当前路径前 \(k\) 页的虚拟分配数。先排除本次请求覆盖的全部旧映射，包括尚未搜索的页。未映射、GC 锁定或当前映射缓存不可见的邻页跳过。邻页查询不更新 LRU，不触发额外闪存读。

\[
C_k=\sum_{g,d}\left[r_{g,d}v_{g,d}^{(k)}
+\frac{v_{g,d}^{(k)}(v_{g,d}^{(k)}-1)}{2}\right],\qquad
J_k=\max_{i\le k}T_i^W+\frac{1}{k}\sum_{i=1}^k P_i
+\alpha\bar t_{\mathrm{READ}}C_k.
\]

每次扩展新增 \(r_{g,d}+v_{g,d}^{(k-1)}\) 对，两个未被改写的邻页之间的冲突对所有候选相同，评分时省略。多页写在每层剪枝前评分，单页主机写在原逐页代价上加入 \(\alpha\bar t_{\mathrm{READ}}r_{g,d}\)。多页规划失败仍沿用原回退逻辑。α 默认为 1，置零时恢复 Req 选址。写入时间、补读、空间压力和同分规则保持原样。

手工 XML 在 Req-RA 基础上设置 `LB_Fine_Space_Req_RA_V3_Enabled=true`，关闭 V2。以下命令对比 V2 与 V3。

```bash
python3 -B experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --trace 1707_6 --factors 0.01 \
  --policies lb-fine-space-req-ra-v2 lb-fine-space-req-ra-v3 \
  --lb-beam-width 4 --lb-read-alpha 1 --jobs 1 \
  --output ../outputs/wl178-req-ra-v3-check
```

`lb-space-summary.csv` 新增 `Read_Group_Pages`（组大小）、`Planned_Group_Conflict_Pairs`（完整多页计划的新增组内冲突对数，含提交时回退的计划）、`Single_Page_Selections`（单页选址数）和 `Single_Page_Group_Conflict_Pairs`（单页选址的新增组内冲突对数）。`Planned_Read_Conflict_Pairs` 仍按整个多页写请求计算，便于对照 V2。实际回读冲突率看 `Multipage_Read_Die_Collision_Percent`。

## LEPA

LEPA 以平均 NAND 读时延为单位，按已分配且尚未完成的读、写、擦除事务估计 die 负载。它先按 CWD 找静态目标，在达到一个编程时延的负载差时选择负载最低的可用 die，再按该 die 的写 plane 指针选 plane。

启用 `Independent_Wordline_Multiplane` 后，使用论文式 (2) 至 (5) 的按 plane 取最大值和未完成写条带估算。调度器可把同一 die 上不同 plane 的就绪事务合并成多平面命令。SOML Read 的原调度设置为 false。该设置下 LEPA 按单平面操作累加读、写、擦除负载。

结果 XML 内的 `LEPA` 记录时延比、改址次数和回放结束时的未完成事务计数。

### WL-aware LEPA

在单平面配置中启用下面两项，即可按 WL 查表估计编程时延。

```xml
<LEPA_Enabled>true</LEPA_Enabled>
<LEPA_WL_Aware_Enabled>true</LEPA_WL_Aware_Enabled>
```

每个 die 按写 plane 指针取得候选页。估计成本包含按原权重计算的读和擦除负载、所有未完成写各自的 tPROG，以及候选 plane 当前写指针所指页的 tPROG。TLC 页按 `PageID / 3` 查询目标块当前 P/E 档的 WL 表。当最优目标的估计成本比原目标至少低一次原目标候选页的编程时延时，选择最优目标。

`LEPA_WL_Aware_Enabled` 默认为 `false`。结果 XML 用 `WL_Aware` 标记此模式，并用 `Outstanding_Program_Time_ns` 记录回放结束时的未完成编程负载。

[Wu 等，IEICE Electronics Express 2025，§3](https://doi.org/10.1587/elex.22.20250435)

## Slacker-WL

基于 Elyasi 等 ASPLOS 2017《Exploiting Intra-Request Slack to Improve SSD Performance》§4.1 的 Rbyp/Wbyp 扩展。使用独立开关 `Slacker_WL_Enabled`（默认 false），要求 PAGE_LEVEL、CWDP、PRIORITY_OUT_OF_ORDER。地址分配保持 CWDP，不与其他选址策略同时启用。WL178 对照使用无缓存、不挂起配置。

TSU 在同一调度批次按 UserIORequest 聚合可参与的主机事务。物理页读写服务时间取当前介质模型估计值和总线传输时间。用 PHY 的 Die 队列和在途时间、Channel 忙时间估计完成时间，扣除位于其后的同 Die 工作。队列中已提交的 GC、映射事务也计入负载。该模型以模拟器当前状态替代原文 §5 的概率估计，不预测尚未进入队列的 GC。不同批次到达的同一请求分别估计，未实现原文的在途写暂停。

在同一 Chip、同一优先级的同类读或写队列中从尾向前查找。前项的剩余裕量严格大于新事务服务时间才允许越过，每越过一项就从该项扣除一次服务时间。遇到同请求、同流同 LPA、同物理块编程、补读依赖或非用户事务时停止。插入后按同批同请求的最大预计完成时间减去各自预计完成时间设置裕量。单个可参与事务的裕量为零。裕量来自估计，不保证实际尾延迟一定降低。

XML 的 Slacker_WL 和 metrics.json 的 slacker_wl 中，Reads/Writes 只计可参与重排的事务，Positive_Slack 计初始裕量为正的事务，Read_Bypasses/Write_Bypasses 计越过的队列项数，Spent_ns 是累计扣除的裕量，不代表节省的时间。

在 MQSim 目录执行以下配对回放与核验。

```bash
make -j8
python3 experiments/run_wl178_traces.py --fixed-temperature \
  --fixed-pairs PT0_RT0 PT-25_RT85 PT85_RT-25 --policies slacker-wl baseline \
  --trace-at 1707_4 0.01 --trace-at 1707_6 0.05 --jobs 6 --output /tmp/slacker-wl-paired
python3 experiments/check_slacker_wl.py /tmp/slacker-wl-paired
```
