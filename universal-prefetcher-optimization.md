# UniversalDataPrefetch 性能优化任务书（bug 修复后现状）

> **⚠️ 2024-09-08 实验更新（本文档 §1-§3 的数据已被以下结论部分修正，见文末"最新实验结论"）**：
> 1. **502 已转正**：null-arm 修复（d788f67）后 3×3 交错样本确认 +1.3%（base 中位 5.97 vs upf 6.05，修复前 −5.0%）
> 2. **profile 层级数据曾大面积失效**：旧 profgen 解码下 99.96% 样本 data-source level 为 unknown（L1%=0、DRAM%=0、平均延迟 22-31 周期——全是假象）；新 profgen（05a6a19b）解码后 unknown≈0.03%，延迟恢复真实值（43-306 周期）。**所有旧 .afdo 的层级数据不可信，做模型类改动前必须重采**
> 3. **520 −2.7% 是真实的**（base 4 样本中位 2.60 vs upf 5 样本中位 2.53，分布仅边缘重叠）
> 4. **502 top-n 扫描**（25/100/400/全量=6.15/6.20/6.31/6.34）：无"毒药档"，收益分散在长尾；插入分布在 ~400 个 gcc 源文件（tree.c 78、df-scan.c 56、tree-vrp.c 45…），无单一热点
> 5. 523 上轮 +3.7% 为 base 侧噪声（本轮 base 自己快了 4.6%）；531/557 单样本 −18%/−15% 也是噪声（复测 ±0.5%）。**<3% 的单样本结论一律复测**

---

> 前置：三个崩溃/退化 bug 已修复并验证（见 `universal-prefetcher-issues.md`，commit efbb9533..257ebe57）。
> 本文档描述**修复后的性能现状**，并给出进一步优化的实验切入点。所有路径可直接使用。

---

## 0. 环境（同前一份文档，简述）

- pass 源码：`/home/lzy/llvm-project`（分支 `feature/universal-prefetcher-dev20`），主文件 `llvm/lib/Transforms/Scalar/UniversalDataPrefetch.cpp`
- 已部署工具链：`/home/lzy/llvm-project/oe_llvm20`（commit 257ebe57 构建，与源码树同源）
- 验证新改动：`cd /home/lzy/llvm-project/build_relase && make clang lld opt -j32`，然后
  `runcpu … --define llvm_root=/home/lzy/llvm-project/build_relase …` 直接切换，无需重装
- SPEC：`/home/lzy/speccpu2017`，`. ./shrc` 后用 `runcpu`；A/B 配置 `config/aarch64-llvm20-upf.cfg`
- 机器：aarch64 鲲鹏 384 核，**无 SVE**（non-faulting-load 路径不可用，走 fallback）

---

## 1. 当前状态总表（ref 尺寸、单拷贝、串行 A/B）

参数含义：**default** = 仅 `-prefetch-verbose-dump` + profile 文件（pass 全默认阈值：min-latency=50、miss-density=0.09）；**loose** = 追加 `-prefetch-max-miss-density=0 -prefetch-min-latency=15`。

| 子项 | base rate | upf rate | Δ | 插入数¹ | 当前参数 |
|---|---|---|---|---|---|
| 500.perlbench_r | 4.33 | 4.27 | **−1.4%** | 111 | default |
| 500.perlbench_r | 4.33 | 3.86/3.89 | **−10%** | 311 | loose |
| 502.gcc_r | 6.23 | 5.92 | **−5.0%** | 588 | default |
| 502.gcc_r | 6.23 | 5.85 | −6.1% | 1208 | loose |
| 505.mcf_r | 4.12 | 4.03 | −2.2% | 8 | loose |
| 520.omnetpp_r | ~2.60² | 2.53–2.56 | ≈持平 | 50 | loose + 稳态 profile |
| 523.xalancbmk_r | 4.81 | **4.99** | **+3.7%** | 111 | loose |
| 525.x264_r | 12.00 | 12.10 | +0.8% | 119 | loose |
| 531.deepsjeng_r | 4.47 | 4.50 | +0.7% | 1 | loose |
| 541.leela_r | 4.43 | 4.43 | 0 | 0³ | loose |
| 557.xz_r | 2.67 | 2.64 | −1.1% | 1 | loose |
| **geomean** | ~4.58⁴ | ~4.48 | **≈ −1.5%** | | |

¹ pass 净插入数（已扣除 525/541 源码自带的 `__builtin_prefetch`：base 二进制 13/9 条；502/500 的 base 二进制为 0 条）
² 520 base 三次采样 2.62/2.63/2.56（`result/CPU2017.076/.099/.100`）；`.097` 里的 1.94 是离群值
³ upf 的 541 二进制连 base 自带的 9 条 builtin 预取都消失了——pass 开启后 builtin 交互异常，见 §2.5
⁴ base geomean 按修正后的 520≈2.6 估算；`result/CPU2017.097` 文件里的 4.43 含离群值，不可直接引用

**结论：修复后无崩溃、无大幅退化，但整体仍约 −1.5%。523 是唯一稳定正收益；500/502 插入为净负收益且参数敏感。**

---

## 2. 各子项现状与机会（按优先级）

### 2.1 502.gcc_r（−5.0%，588 条插入，最大负收益）

- gcc_r 的 profile 有 5.6 万条负载（2755 条 lat≥50），pass 在默认阈值下插了 588 条仍 −5%
- 工作负载特征：编译器大表（token/哈希表）随机访问为主——很多候选可能是**真随机 gather**（预取无效，插了白插还占预算），或 HW prefetcher 已覆盖的流
- 排查方法（二分定位负收益插入）：
  1. `-prefetch-top-n=N` 从 10/20/50/100 递增跑 ref（每次重编约 1 分钟 + ref 约 4 分钟），观察 rate-vs-N 曲线，找出收益拐点
  2. 用 `upf_logs/502.gcc_r.prefetch_dump.txt`（profiled loads 按函数分布）+ `upf_logs/502.gcc_r.cpugcc_r.locations.txt`（最终落点）挑出插入最密的函数，逐函数加黑名单/白名单验证
  3. 检查这些候选的 **source 分布**：profile 里 src={L1,L2,L3,DRAM} 与 tlbwalk 字段——若大量 tlbwalk，预取方向就错了（该做的是 huge page 或 TLB 预取而非 data prefetch）
- 代码侧检查点：502 的插入是否大量落在 partial-inline 克隆切片上（`-prefetch-partial-inline-threshold=50`）——克隆体本身加大 icache/分支压力

### 2.2 500.perlbench_r（default −1.4% / loose −10%，参数极敏感）

- 关键数据：min-latency 15→50，插入 311→111，性能 −10%→−1.4% —— 说明**低延迟档候选全是毒药**
- 值得注意：**修复前**旧 pass default（190 条）曾 +1.2%；修复后 default（111 条）−1.4%。写入窗口拒绝 + 成本模型修复改变了候选集合——如果追 500 的收益，可对比新旧候选集差异（dump 文件在 git 历史里可复现）
- 建议：跑 25 档（当前配置改 `-prefetch-min-latency=25` 重编重跑，~6 分钟/轮），并试 `-prefetch-top-n=20/50` 限流
- runops 主循环（`Perl_pp_runops` 系列）是插入手数敏感区，dump 里看哪些函数占了大部分插入

### 2.3 520.omnetpp_r（已持平；曾 −40%）

- 稳态 profile（启动后等 60s 再采 30s，1.5M 样本）已使插入点从 cPacket::dup/sendDelayed 转移到 string 析构等路径，退化消除
- 剩余机会：base 三次采样方差大（2.56–2.63，±1.5%），需 2-3 样本才能分辨 <2% 的变化；可试 `-prefetch-distance-factor` 1.0/1.5/2.0 三档
- **方法论教训（应进收益模型）**：启动期 10s 采样的 profile 把预取引向构造/析构热路径造成 −40%——pass 是否应该对"profile 时间窗口 ≠ 稳态"有防御？至少 issue 文档已记录；代码侧暂无对策

### 2.4 523.xalancbmk_r（+3.7%，唯一正收益）

- **先搞清为什么赢**：插入点集中在哪（`upf_logs/523.xalancbmk_r.cpuxalan_r.locations.txt`）、对应的 profile 形状（高 DRAM 占比 + 低 tlbwalk？）、循环形状（流式 or 链式）——把成功模式提炼成对 502/500 的启发式（例如：候选 load 的 src 分布 DRAM 占比 > X% 才插）
- 顺带验证 50 档是否更好

### 2.5 541.leela_r（零插入 + builtin 消失异常）

- delinquent load 在未导入被调用者中（ThinLTO 跨模块已知局限）。链接期显式导入可解：
  ```bash
  -Wl,-mllvm,-thinlto-workload-def=<json映射> -Wl,-mllvm,-avail-extern-to-local
  ```
  需先从 profile/dump 确定调用者/被调用者对再写 json
- **bug 疑点**：upf 的 541 二进制 prfm=0，而 base 有 9 条（源码自带 builtin）——pass 开启后 builtin 预取被吞掉了。查 pass/管道对既有 `llvm.prefetch` 内建的处理（是否被 UniversalPrefetchAnnotation/Prefetch pass 删除或替换后未回填）

### 2.6 低优先：505/531/557（1–8 条插入，噪声级）

样本量太小，无需单独优化；若 geomean 要抠极限，505 试 default 档即可。

---

## 3. 建议实验顺序（性价比排序）

1. **502 二分**（top-n 递增）→ 定位负收益插入的函数/路径类别 → 在 pass 里加启发式拒绝（如 DRAM 占比门槛、tlbwalk 门槛、流式循环跳过）。502 占 −5%，修复一半就是 +2.5%
2. **500 分档**（25 档 + top-n 限流）→ 预期回到 ±0~+1%
3. **523 归因** → 提炼成功启发式 → 反哺 502/500
4. **541 builtin 吞噬 bug**（正确性，量小）
5. **541 跨模块导入**（功能补全）
6. 全套回归：`llvm/test/Transforms/UniversalDataPrefetch/`（当前 85/85）+ lit 全套（9945/9945），新增启发式必须带先失败后通过的 lit 测试

---

## 4. 实验方法论（重要，踩过的坑）

- **迭代速度**：改 pass 后只需重链受影响子项（pass 在 LTO backend）：
  ```bash
  cd /home/lzy/llvm-project/build_relase && make clang lld -j64
  cd /home/lzy/speccpu2017 && . ./shrc
  find benchspec/CPU/502.gcc_r -name "*upf_opt*" -exec rm -rf {} +   # 必须清，SPEC 有不可靠的 up-to-date 缓存
  runcpu --config aarch64-llvm20-upf.cfg --define upf --define llvm_root=/home/lzy/llvm-project/build_relase \
         --define build_ncpus=384 --tune base -a build 502.gcc_r
  runcpu --config aarch64-llvm20-upf.cfg --define upf --define llvm_root=/home/lzy/llvm-project/build_relase \
         --size ref --copies 1 --tune base 502.gcc_r          # ~4 分钟
  ```
- **噪声**：单拷贝 ref 的 run-to-run 噪声约 ±1–3%；**520 必须采 2-3 个样本**；<2% 的结论需要复测
- **公平性**：A/B 两侧必须同轮串行跑（共享内存带宽，禁止并行）；两侧工具链版本必须一致
- **数预取**：`llvm-objdump -d <bin> | grep --text -cE 'prfm|prfum'`（ugrep + NUL 陷阱，必须 --text；prfum 也是 pass 编码）
- **pass 决策日志**：链接期 `-Wl,-mllvm,-prefetch-verbose-dump` → 输出在 `benchspec/.../build_base_upf_opt.0000/make.out`（多 exe 子项如 525 是 `make.<exe>.out`）
- **不要用** `-fprofile-sample-use`（会引入 sample-PGO 内联/layout 混淆归因）；profile 只走 `-mllvm -prefetch-profile-file=`

---

## 5. 工件索引

| 文件 | 内容 |
|---|---|
| `config/aarch64-llvm20-upf.cfg` | 当前配置：500/502=default，其余=loose（改参数直接编辑对应子项的 LDCFLAGS/LDCXXFLAGS 行尾追加 `-Wl,-mllvm,-prefetch-…`） |
| `upf_profiles/*.afdo` | SPE load profile（500/502/… 为 10s 窗口；520 为稳态 30s 窗口） |
| `upf_logs/*.prefetch_dump.txt` | pass 决策日志（每函数 profiled loads） |
| `upf_logs/*.locations.txt` | 当前归档二进制的 prfm 落点（函数@file:line）⚠️ 注意 500/502 是 default 档、其余是 loose 档 |
| `upf_bins/{base,upf}/` | 二进制归档（upf 侧 500/502=default 档、其余=loose 档） |
| `result/CPU2017.097` | 新工具链 base（520 行是离群值） |
| `result/CPU2017.098` | 新工具链 upf loose 全套 |
| `result/CPU2017.099/.100` | 520 base/upf 复测样本 |
| `result/CPU2017.102` | 500/502 upf default 档 |
| `upf_report.sh <base.txt> <upf.txt>` | 对比表（输出有重复行，自行 sort -u） |
| `universal-prefetcher-issues.md` | 三大 bug 的根因与修复记录（回归排查时参考） |

## 6. 参考基线（修复前后对比，防回归）

| 子项 | 修复前 upf | 修复后 upf（同参数） |
|---|---|---|
| 502 default | 必崩（770 条） | 5.92，588 条 |
| 502 loose | 必崩（1463 条） | 5.85，1208 条 |
| 500 loose | 链接期 lld 断言 | 3.87，311 条 |
| 520 loose+旧profile | 1.56（−40%） | 2.53–2.56（新 profile 后） |
| 523 loose | 4.89（−3.0%） | 4.99（+3.7%）——修复同时改善了该子项的选择质量 |

---

## 7. 最新实验结论（2024-09-08，null-arm 修复 d788f67 之后）

### 7.1 502 收益归因（任务 1 完成）

**top-n 扫描**（`upf_sweep502.sh <N>`，每点 = 重编 + ref 单样本）：

| N | prfm | rate | 对照 base 6.27 |
|---|---|---|---|
| 25 | 387 | 6.15 | −1.9% |
| 100 | 519 | 6.20 | −1.1% |
| 400 | 536 | 6.31 | +0.6% |
| 全量 | 540 | 6.34 | **+1.1%** |
| 全量（3×3 中位） | 540 | 6.05 | base 中位 5.97 → **+1.3%** |

- **无"毒药档"**：曲线单调上行，收益分散在长尾候选（与 500 的"低延迟档全毒"形态完全不同）
- 插入分布极广（~400 个文件），单函数最多 7 条——没有可一击泛化的"黄金函数"
- **真正的瓶颈是 profile 质量**：旧 profgen 解码下 502 的 137.9 万条样本 99.96% level=unknown，pass 拿到的 src 分布基本为空（L1%=0、DRAM%=0、平均延迟 22-31 周期不真实）。新 profgen（05a6a19b）解码后 unknown≈0.03%、延迟 43-306 周期、L1/L2/L3/DRAM 分布完整
- 用新 profile 重插（536 条）后 502 单样本 6.10——与旧 profile 分布重叠，**性能未变，但成本模型的输入从垃圾变成了真实数据**（这是后续所有模型类优化的前提）
- 泛化建议：**先重采全部子项 profile（新 profgen）再谈模型调优**；重采时保持 raw perf.data + 记录 buildid 对应的 run 目录，转换用 `perf buildid-list` 取路径

### 7.2 520 判定（任务 2 完成）

| | 样本 | 中位 | 均值 |
|---|---|---|---|
| base | 2.62/2.63/2.56/2.59 | 2.60 | 2.60 |
| upf | 2.53/2.56/2.49/2.56/2.39 | 2.53 | 2.51 |

**−2.7% 真实**（中位数口径；分布仅边缘重叠）。50 条插入在 omnetpp 上是小幅净负——旧 −40% 已由稳态 profile 消除，残余成本可能来自 string 析构路径的插入（`upf_logs/520.omnetpp_r.omnetpp_r.locations.txt`），建议对 520 试 default 档（50 条→更少）或关掉该子项插入

### 7.3 全量重采后 A/B（新 profgen profile + d788f67，2024-09-08）

新 profile（unknown≈0，lat≥50 样本量普涨，502 2755→3782）重建后插入数变化：502 784、523 192、500 135、541 7、531 0。

**串行全量 A/B（result .153/.154）出现系统性漂移**：geomean −2.2%，但零插入的 531 对照组也 −2.7%——两侧相隔 ~50 分钟的环境漂移 ±2-3% 污染全部对比。**逐子项交错配对复测（upf_pairs.sh）**：

| 子项 | base | upf | 配对Δ | 串行轮Δ | 结论 |
|---|---|---|---|---|---|
| 523 | 4.96 | 5.01 | **+1.0%** | −6.8%✗漂移 | 新 profile 下转正 |
| 557 | 2.62 | 2.62 | 0 | −4.5%✗漂移 | 2 条插入无影响 |
| 500 | 4.29 | 4.31 | **+0.5%** | −2.3%✗漂移 | 历史最好成绩 |
| 502 | （3×3）5.97→6.05 | | **+1.3%** | | 双方法一致 |
| 520 | 2.60（n=4） | 2.53（n=5） | **−2.7%** | | 唯一真实退化 |

**最终判定（仅采信配对/多样本数据）**：502 +1.1~1.3%、523 +1.0%、525 +0.8~1.7%（两轮独立正）、500 +0.5%、557/531/541 ≈0、**520 −2.7%（唯一真实退化）**。全套 geomean ≈ **+0.5%**。

**方法论定论**：串行分侧 A/B 在本机有 ±2-3% 漂移，一律用 `upf_pairs.sh` 交错配对；<3% 单样本结论必须复测。

### 7.4 三个遗留项确认结果（2024-09-08）

**① 520 残余退化——确认并已处置**：
- 参数无法挽救：default 档插入集不变（44 条，候选延迟本来就 ≥50）；top-n=10 也不变（44 条全部源自最热 10 条负载的多次放置）；配对实测 −1.5%（与历史 −2.7% 一致方向）
- **根因特征**：520 的热负载 avg_lat 73.9 周期、**tlbwalk 占 18%**（523 赢家：lat 33.9、tlbwalk 2.1%）——候选是 **TLB walk 主导**，prfm 数据预取救不了页表遍历
- **处置**：配置中已摘除 520 的 pass 段（跑 base 等价物，注释保留在 `config/aarch64-llvm20-upf.cfg`）；**给 pass 的模型建议：把 tlbwalk 占延迟预算的比例作为拒绝特征**（tlbwalk 数据就在 profile 里）

**② 502/523/525 正收益归因——完成特征提炼**：
- 各子项 top 热负载形态（新 profgen 解码后）：
  - 523（+1.0%）：top50 avg_lat=33.0，L1 88.3%，tlbwalk 2.1% —— 低延迟 L1 密集
  - 502（+1.1~1.3%）：全档 avg_lat 22-31，L2 主导 8-27%，tlbwalk 1.2-1.9%，**DRAM≈0** —— 收益来自长尾流式循环（gcse/bitmap/tree 操作，见 locations）
  - 525（+0.8~1.7%）：83 条，两轮独立为正
  - 520（−2.7%）：top50 avg_lat=73.9，**tlbwalk 18.0%** —— 反例特征
- **可提炼的赢家/输家判别特征：tlbwalk 占比（负信号）、DRAM 占比（本机热负载普遍 ≈0，说明真正的 DRAM 受限负载在冷尾，pass 排名上不去——这解释了整体只有 ~+0.5% 的天花板）**
- 建议 pass 侧实验：①tlbwalk 拒绝阈值；②把候选排名从 count×latency 改为 count×(DRAM 延迟分量)，或对 L1/L2 命中为主的候选降权

**③ 541 builtin 吞噬——现象确认，机制待查**：
- base 二进制 9 条 builtin：`_Vector_impl_data` 8 条 + `_Rb_tree_header` 1 条（leela 源码的 vector 迭代预取）
- upf 二进制 7 条：`__destroy<KoState*>` 6 条 + `~KoState` 1 条 —— **全部是 pass 插入，9 条 builtin 无一存活**
- 性能影响 0%（4.44=4.44），但机制需要查：pass 开启为何导致既有 `llvm.prefetch` 全部消失（怀疑 annotation pass 挂 `!load_prof` 元数据后改变了后续向量化/展开决策，或 pass 对已有 prefetch 的处理有删除路径）——`llvm/test/Transforms/UniversalDataPrefetch/` 下可加"已有 builtin prefetch 在 pass 开启后保留"的 lit 测试

### 7.5 下一步（更新）

1. **520 残余 −2.7%**：50 条插入（string 析构路径为主）净负，试 default 档或对 520 禁插/限 top-n——这是当前唯一确定的负收益点
2. 502（784 条）/523（192 条）在真实层级数据下的 +1% 量级收益已可归因：用 `upf_logs/*.locations.txt` 对比新旧 profile 的插入点差异（523 新增了哪些函数），提炼"真层级数据下的赢家特征"
3. 541 builtin 吞噬排查（upf 7 条 vs base 9 条 builtin 的交互）
4. 525 连续两轮 +1~2% 但插入数从 119→83，同样值得归因

---

## 8. tlbwalk 拒绝启发式：实测证伪（2026-09-09）

按 §7.4 ① 的建议在 pass 里实现了 tlbwalk 拒绝特征，**实测证伪，未合入默认路径**。记录于此以免重蹈。

### 8.1 实现与离线预测

`isDelinquentLoad` 前置一个谓词 `isTranslationBound`：`tlbWalkShare > 0.15 && tlbWalkShare > cacheSlowShare`（两个条件缺一不可——只用绝对阈值会误伤 523 的 `ValueVectorOf::size`，它 tlb 19.7% 但 L3 39.5%）。新开关 `-prefetch-max-tlbwalk-share`（默认 0.15，设 1.0 关闭）。

离线用 `upf_profiles/*.afdo` 复刻模型后预测：该规则拒掉 520 top10 中的 5 条、502/523 top10 各 0 条。

### 8.2 实测：预测完全落空

同一工具链、`tlbshare=1.0` 侧精确复现归档计数（784/44/192），确认无混淆变量。

| 子项 | OFF(1.0) | ON(0.15) | Δ |
|---|---|---|---|
| 502 | 784 | 739 | −45 |
| **520** | 44 | **43** | **−1** |
| **523** | 192 | **118** | **−74** |

523 配对复测（rebuild + run 交错，runtime 越低越好）：

| 轮 | OFF | ON |
|---|---|---|
| 0 | 220 | 214 |
| 1 | 213 | 231 |
| 2 | 214 | 217 |
| 3 | 211 | 214 |
| **中位** | **213.5** | **215.5**（ON 慢 0.9%） |

4 对里 3 对 ON 更慢。**无收益证据**。

### 8.3 根因：§7.4 的归因犯了集合错误

§7.4 说"520 的热负载 tlbwalk 占 18%，候选是 TLB walk 主导"。但**"profile 里 top50 最热的 load"和"pass 实际插预取的 load"是两个几乎不相交的集合**——本节和 §7.4 都在前一个集合上做统计，然后把结论套到后一个集合上。

直接查 `llvm-symbolizer` 解出的真实落点：

- **520 的 44 条插入**集中在 gate 名字查找族：`cModule::gateDesc`(cmodule.cc:396) 16 条、`findGateDesc` 3 条、`gateBaseId`/`findGate`/`hasGate`/`addGate`/`setGateSize` 各 2 条，加 `cPacket` 拷贝/析构 8 条。**不含**任何 §7.4 点名的 `cGate::deliver`/`isTerminated`（那些是热但没被插预取的 accessor）。所以 tlbwalk 规则动不了 520，符合预期之外但符合事实。
- **523 丢掉的 74 条**集中在 `XMLReader::getName/getQName/getSpaces/skipSpaces/skippedChar/peekString/handleEOL` —— xalancbmk 的 XML 扫描热循环，正是 §7.2/§7.4 归因的赢家来源。查这些 load 的 profile：`peekNextChar@6` tlb=31.4% **cache=0.0%**、`endElement@12` tlb=61.1% cache=0.0%、`getReaderNum@2` tlb=16.4% cache=0.0%。

**即 523 的赢家预取本身就是 tlbwalk 驱动的**（cache 占比为 0，唯一让它们进入候选的就是页表遍历份额）。这也符合硬件事实：AArch64 的 `prfm PLD` 会做地址翻译并填 TLB，本来就能掩盖 page walk。§7.4"prfm 数据预取救不了页表遍历"的物理判断不成立。

### 8.4 520 的新线索（未验证）

查 520 实际插入点对应的 profile 条目，共同形态是**平均延迟低、样本量小、靠 `slowLatency` 从极小的 slow share 反推出巨大延迟**：

| load | cnt | avg | 反推 slow | cache% |
|---|---|---|---|---|
| `gateDesc@2` | 1406 | 9 | 343 | 0.4% |
| `findGateDesc@13` | 960 | 52 | 671 | 5.3% |
| `cModule::gate(char*,int)@64926` | 686 | 76 | 775 | 1.3% |
| `sendDelayed@50` | 908 | 118 | 832 | 0.4% |

对照 523 赢家 `stringLen@10.1` cnt=**669412**、502 赢家 `bitmap_ior_into` cnt=10519。

即：一条平均 9 周期（L1 命中）、只有 1406 个样本的 load，因为 0.4% 的尾部样本碰上大 `MaxLat`，被 `slowLatency` 反推成 343 周期而入选，然后在 `gateDesc` 的 16 个内联副本里各插一条。`PrefetchMinExposedStall` 默认只有 4 周期，拦不住。

**下一个值得试的杠杆是样本量/尾部重构的置信度，而不是 tlbwalk。** 但必须吸取本节教训：**任何新启发式在实现前，先用 `llvm-symbolizer` 解出真实落点、再查那批 load 的 profile 形态**，不要在 profile top-N 上做统计。

### 8.5 复现工具

- `/tmp/upfab/locs.sh BINARY` — 解出 prfm 落点（`llvm-objdump` 地址需加 `0x` 前缀喂给 `llvm-symbolizer`）
- `/tmp/upfab/pair_tlb.sh BENCH N` — 同一 pass 两种参数的 rebuild+run 交错配对
- `config/aarch64-llvm20-upf.cfg` 已参数化 `%{tlbshare}`（默认 0.15），`--define tlbshare=1.0` 关闭

---

## 9. 520 根因确认：trip count，不是 profile（2026-09-10）

§8.4 的猜测（"靠稀疏尾部样本反推入选"）**也被证伪**。这次先给 pass 加了权威工具再下结论。

### 9.1 新工具：每条插入的决策记录

`-prefetch-verbose-dump` 现在在每条预取真正生成后打印一行（`reportInsertion`），含被预取 load 的 file:line、所属函数、layer，以及 count / avg / max / 各层级占比 / tlbwalk / cachemiss / slowlat / exposed。整行一次写出，避免 ThinLTO 多后端线程交错。

```bash
cat benchspec/CPU/<b>/build/build_base_upf_opt.0000/make*.out | grep --text '^\[Prefetch\] placed in'
```

**这是 §8 教训的工具化**：不要再从 profile top-N 反推 pass 行为。

### 9.2 真实插入点的 profile 形态：520 全面优于赢家

| 子项 | N | count p10/中位/p90 | avg 中位 | slowlat 中位 | exposed 中位 | tlbwalk | cachemiss |
|---|---|---|---|---|---|---|---|
| **520 输** | 41 | 936 / 1161 / 1790 | 52 | 680 | 35.4 | 0.059 | 0.018 |
| 523 赢 | 127 | 8 / 168 / 234558 | 26 | 136 | 18.7 | **0.105** | 0.004 |
| 502 赢 | 447 | 3 / 106 / 536 | 29 | 227 | 12.9 | 0.056 | 0.008 |

520 的插入点样本量最高、延迟最高、exposed stall 最高、tlbwalk 最低——**每一个 profile 维度都比赢家更"该预取"**。§8.4 的方向完全反了（它猜 520 样本稀疏，实际 p10=936 而赢家 p10 只有 3–8）。

扇出复制也不是判别特征：520 有 79% 的插入来自扇出>1 的 load，但 502（赢家）也有 66%，max 扇出 30。

### 9.3 根因：短循环 + trip count 不可知

520 的 41 条里 37 条是 `layer=chain`，其中 **27 条是同两个 load 被复制进 13–14 个调用者**，都在 `cModule::findGateDesc`：

```c
for (int i=0; i<descvSize; i++) {                                    // cmodule.cc:370
    const cGate::Desc *desc = descv + i;                             // :372 ← 被预取
    if (desc->namep && strcmp(desc->namep->name.c_str(), gatename)==0) // opp_string.h:75 ← 被预取
```

**按名字线性搜索 gate 描述符数组。omnetpp 模型里模块通常只有 2–8 个 gate**，循环跑几次就退出，预取的 `descv[i+n]` 永远等不到消费者；地址计算 + prfm 是纯开销，且被复制进 14 个调用者，每次消息发送都要付。

pass 侧的机制（`UniversalDataPrefetch.cpp`）：

```cpp
unsigned estimateTripCount(Loop *L) {
  unsigned Known = SE->getSmallConstantMaxTripCount(L);   // descvSize 是运行时字段 → 0
  if (!Preheader || !L->getHeader()->getParent()->hasProfileData())
    return Known;                                          // ← 这里就返回 0 了
  ... BFI 比值 ...
}
bool fitDistanceToTripCount(Loop *L, unsigned &Distance) {
  unsigned TripCount = estimateTripCount(L);
  if (!TripCount || TripCount > Distance) return true;     // 未知 = 当作足够长，全距离放行
```

**关键：本项目全程不用 `-fprofile-sample-use`（§4，为避免 sample-PGO 内联/layout 混淆归因），所以 `hasProfileData()` 对每个函数都是假，`estimateTripCount` 里的 BFI 分支在整个测量活动中是死代码。** 于是所有 SCEV 界不住的循环一律按"足够长"放行。

这解释了为什么所有基于 profile 的假设都失败：**判别特征是 trip count，而 SecLoadProfile 里没有 trip count，pass 也没在用它推 trip count**。523/502 的未知 trip count 循环（XML 缓冲扫描、bitmap 字循环）真的很长，乐观默认对它们是对的；520 的恰好只有 4 次。

### 9.4 下一步（有依据的）

1. **让 pass 从自己的 profile 推 trip count**。`.afdo` 里已有函数体的逐行样本（`llvm-profdata show --sample` 的 `Samples collected in the function's body`），循环头所在行与循环外行的样本比就是平均 trip count 的估计。这条路不需要 `-fprofile-sample-use`，不引入 sample-PGO 的混淆。
2. 兜底：`fitDistanceToTripCount` 对"trip count 完全不可知 + layer=chain + 同一 load 扇出到多个调用者"这一组合改为拒绝或大幅缩短距离——520 的 27 条正好落在这个交集里，而 523 扇出最大的那条只有 count=37（无关紧要），502 的高扇出条目 count=3。
3. 验证仍按 §8.5：改完先看 `placed in` 记录确认动的是预期那批，再 `upf_pairs.sh` 配对复测。

---

## 10. profile trip-count 估计：实现并实测（2026-09-10）

§9.4 建议的"用 profile 推 trip count"已实现。**§9.4 的第一版方案（循环头/循环外**行样本**比）不可行**——`.afdo` 的 body samples 与 load profile 条目逐字相同，是访存采样数不是执行次数，preheader 没有 load 就没有条目。

可行的形式：SPE 按访存操作定速采样，所以 `!load_prof` 的 `Count` 正比于该 load 的动态执行次数。分子取循环体内被标注 load 的最大 Count，分母取**支配 preheader 的**循环外 load 的最大 Count，比值即平均 trip count。全部数据已在元数据里，不需要 `-fprofile-sample-use`，不扰动内联/layout。

开关 `-prefetch-profile-trip-count`（`UniversalDataPrefetch::profileTripCount`）。

### 10.1 估计器本身是准的

| 函数 | 分母（循环外） | 分子（循环内） | 估计 trip |
|---|---|---|---|
| 520 `findGateDesc` | 867（line 363） | 960（line 372） | **1** |
| 523 `XMLString::stringLen` | 28997（off 2.1） | 669412（off 10.1） | **23** |

分母必须限定"支配 preheader"：`findGateDesc` 的 offset 33（line 392 的 `}`，4564 个样本）是 DebugLoc 漂移的产物，不支配 preheader，否则会把估计压到 0.2。

### 10.2 但没打到目标，且净负

| 子项 | prfm OFF → ON | 配对复测（3 轮） |
|---|---|---|
| 502 | 784 → 674 | **中性**（中位 232→231s，rate 6.09→6.13） |
| 523 | 192 → 183 | **−1.8%**（3/3 轮更慢，rate 4.88→4.77） |
| **520** | 44 → **44** | 未动 |

**关键教训：520 的 27 条 `layer=chain` 预取绕过了 trip count 检查。** Direction A 把预取放在**调用者**的调用点，`fitDistanceToTripCount` 问的是调用者的循环，不是被调用者里那个真正短的循环（`C.L` 对 Layer 3 候选是 nullptr）。所以估计器对 `findGateDesc` 算出 trip=1 是对的，但那个数字根本没参与 Direction A 的决策——只有 `findGateDesc` 内部那 2 条 `layer=loop` 被拒掉了。

502 少插 110 条而性能不变，说明这批预取本来就既不帮忙也不碍事；523 少插 9 条却稳定慢 1.8%，说明被拒的那批（`XMLString::equals` 在 `DOMConfigurationImpl` 各调用点的 chain 预取）是在挣钱的。

**默认关**（`cl::init(false)`，cfg 里 `%{tripcount}` 默认 false）。

### 10.3 尚未验证的下一步

520 唯一没被触碰过的杠杆：**让 Direction A 查被调用者所在循环的 trip count**。`findGateDesc` 的 trip=1 已经算得出来，只是没被送到 Layer 3 的决策路径上。这是第一个直接瞄准 520 那 27 条的方案（前三个都不是）。仍须按 §8.5 验证：先看 `placed in` 记录确认动的正是那 27 条，再配对复测。

---

## 11. 测量方法论失效：本机 A/B 一直没有绑核（2026-09-10）

**本节推翻的不是某一个启发式，而是 §7 之后所有 <5% 的结论，包括 §8 和 §10 判定的两个"负收益"。**

### 11.1 怎么发现的

追 520 的 −2.7% 时做了一个三臂对照：`base` / `upf 但把 -prefetch-min-latency 调到 100000 使其一条不插` / `upf 正常 44 条`。三轮结果（runtime，越低越好）：

| 轮 | base | upf 0 插入 | upf 44 条 |
|---|---|---|---|
| 1 | 505 | 511 | 506 |
| 2 | 503 | 505 | 568 |
| 3 | 500 | 510 | 513 |
| 中位 | 503 | **510** | 513 |

"pass 跑了但一条不插"比 base 慢 1.4%，三轮方向一致。于是去比二进制——

```bash
llvm-objdump -d --no-show-raw-insn BIN | sed -E 's/\.llvm\.[0-9]+//g'
```

**两份 `.text` 逐指令完全相同**（309493 条指令，唯一差异是内部符号的 `.llvm.<hash>` 后缀，它由构建目录名派生，`upf_base` vs `upf_opt`）。同一份代码测出 503 vs 510。

再做同一份二进制放进 A/B 两槽位的对照：**504 vs 590**。

同一份代码的全部实测值：500 / 503 / 504 / 505 / 505 / 510 / 511 / 590 —— **跨度 18%**。

### 11.2 根因：4 NUMA node + 零绑定

```
Socket(s): 2     NUMA node(s): 4     CPU(s): 384 (SMT2)
node distances:  10 15 20 20 / 15 10 20 20 / 20 20 10 15 / 20 20 15 10
```

`config/aarch64-llvm20-upf.cfg` 里**没有任何 `submit` / `numactl` / `taskset`**。单拷贝 ref 跑在哪个 node、内存首次触碰落在哪个 node、中途会不会被调度器迁到另一个 socket，全部随机。跨 socket 访存距离是本地的 2 倍。

而 §12 刚测出 **520 是全套最 DRAM 受限的子项**（1.81% 样本到内存，是 523 的 10 倍、502 的 17 倍）——它对 NUMA 落点最敏感，也正是本项目噪声最大、结论翻来覆去的那个子项。这不是巧合。

### 11.3 被污染的结论清单

固定顺序"A 先跑 B 后跑"叠加这种噪声，会系统性地惩罚后跑的那一侧。本项目所有配对测量都是这个顺序，包括：

| 结论 | 出处 | 顺序 | 需要重做 |
|---|---|---|---|
| 520 −2.7%「唯一真实退化」 | §7.2（n=4/5） | base 先 | **是** |
| tlbwalk 拒绝 −1.8% | §8.2（3/4 轮） | OFF 先 | **是** |
| trip-count −1.8% | §10.2（3/3 轮） | OFF 先 | **是** |
| 520 Layer3 关掉更慢 | §12 二分 | true 先 | **是** |
| 523 +1.0% / 502 +1.1~1.3% / 500 +0.5% / 525 +0.8~1.7% | §7.3 | — | **是** |

§7.3 其实已经出现过警告信号：「零插入的 531 对照组也 −2.7%」。当时归因为"环境漂移"并改用交错配对，但**交错配对并不能消除 NUMA 落点随机性**，只是把它从轮间搬到了轮内。

### 11.4 处置

配置里加上（`--define nobind` 可关掉回到旧行为）：

```
intrate:
    copies            = %{rate_copies}
%ifndef %{numanode}
%   define  numanode 0
%endif
%ifndef %{nobind}
    submit            = numactl --cpunodebind=%{numanode} --membind=%{numanode} $command
%endif
```

生效验证：`benchspec/CPU/<b>/run/run_base_refrate_*/speccmds.cmd` 里应出现 `numactl --cpunodebind=0 --membind=0`。

### 11.5 新的测量纪律

1. **任何 A/B 之前，先跑同一份二进制的对照**，确认噪声底噪低于待测效应。这一步本项目从未做过，代价是四个错误结论。
2. 判定"两个构建不同"之前，先比 `.text`：`llvm-objdump -d --no-show-raw-insn | sed -E 's/\.llvm\.[0-9]+//g'`。相同就不用测。
3. 固定顺序的配对有顺序偏差，噪声大时会伪装成效应。要么 ABBA 交替，要么随机化。
4. 绑核后重新建立噪声底噪，再决定多少样本量够用。

### 11.6 绑核前后的噪声底噪（实测，同一份二进制）

`numactl` 本机没装，改用 `taskset -c 0-95` 绑到 node0 的 96 个核，内存靠 first-touch 落到本 node。

⚠️ CPU 列表必须**内联写死**：SPEC 的 `%define` 会把 `0-95` 当算术求值成 `-95`，
`taskset -c -95` 让每次运行秒退（报告里 runtime 显示 0.00xxx 秒）。

| | n | 样本（秒） | 中位 | 极差 | 标准差 |
|---|---|---|---|---|---|
| 不绑核 | 8 | 500 503 504 505 505 510 511 **590** | 505 | **90（18.0%）** | 28.2 |
| 绑核 | 5 | 503 505 506 508 517 | 506 | **14（2.8%）** | 4.9 |

**绑核把噪声底噪从 18% 压到 2.8%。但 2.8% 仍然大于本项目追的绝大多数效应（1~2%）。**

直接后果：**n=3~5 的配对测量支撑不了任何小于 ~3% 的结论。** §7 之后所有 ±1~2% 的
数字（520 −2.7%、523 +1.0%、502 +1.1~1.3%、500 +0.5%、tlbwalk −1.8%、
trip-count −1.8%）都在噪声底噪之内，一个都不成立。

下一步要么把样本量提到能压住 2.8%（同侧 n≥10 取中位），要么继续降底噪
（关 SMT、锁频、绑到单个 core cluster、多拷贝取总吞吐）。在底噪降到待测效应
以下之前，继续调 pass 是在拟合噪声。

### 11.7 绑单核后的噪声底噪（2026-09-11）

跑的都是单拷贝单线程，所以绑**一个逻辑核**就够，且取最大号——低号核上系统活动多，高号核安静。383 在 node3（288-383），SMT 兄弟是 382，内存靠 first-touch 落到 node3。

```
%ifndef %{nobind}
    submit            = taskset -c 383 $command
%endif
```

同一份二进制重复跑（520.omnetpp_r）：

| 配置 | n | 中位 | 极差 | 标准差 | **CV** |
|---|---|---|---|---|---|
| 不绑核 | 8 | 505 | 90（18.0%） | 28.2 | **5.58%** |
| 绑 96 核（0-95） | 5 | 506 | 14（2.8%） | 4.9 | 0.96% |
| **绑单核（383）** | 8 | 507 | **10（2.0%）** | 3.4 | **0.67%** |

**CV 5.58% → 0.67%，8 倍改善。每侧 n=5 取中位时可分辨约 1.2% 的差异。**

绑单核样本序列 `511 505 506 507 504 507 512 514` 还说明两件事：

- **首次运行偏慢**（511，冷页缓存）——每组测量丢弃第一次
- **末尾轻微上漂**（512、514，热漂移）——固定顺序 A-then-B 会系统性惩罚后跑的一侧，必须 **ABBA 交替**

### 11.8 当前测量纪律（结论）

1. 配置里已绑 `taskset -c 383`（`--define nobind` 关掉）
2. 每组测量丢弃第一次运行
3. ABBA 交替，不用固定的 A-then-B
4. 每侧 n≥5，取中位数
5. 小于 1.2% 的差异不下结论
6. 换基准/换机器要重新测底噪——本节的数字只对 520 + 这台机器成立

### 11.9 换机器之后重测底噪：配对区间半宽 1.99%（2026-09-13）

工程迁到了另一台机器，11.8 第 6 条要求重测。同一份二进制两个槽位，520.omnetpp_r，丢弃预热，n=5（`control3.sh`）：

```
round      slotA      slotB       diff     diff%
1            495        500         -5    -1.01%
2            490        487          3    +0.61%
3            490        492         -2    -0.41%
4            475        492        -17    -3.58%
5            493        492          1    +0.20%

slotA median 490, slotB median 492
paired -0.82% (positive = slotA slower)  95%CI [-2.81%, +1.18%]
2/5 rounds slotA slower; largest single-round spread -3.47%
```

**要读的是半宽 1.99%，不是点估计 −0.82%。** 两件事各自说明为什么：

- 点估计不可信的原因是协议。`control3.sh` 固定先跑 slotA 再跑 slotB，于是"一对里第一次运行"的所有效应（页缓存、频率爬升）全部落在 slotA 上，表现为偏置。而真正在用的 `upf_ab.sh` 是 ABBA 交替的，这类效应会抵消。用比被测协议更严的协议去量底噪，量出来的是被测协议不会有的偏置。这条已经写进新的 `control4.sh`（ABBA 同二进制对照），502 的队列用的是它。
- 半宽可信，因为它就是同一份二进制在同一个配对统计下产生的离散度，而所有结论都是用这个统计得出的。

**它说明什么，以及不说明什么。** 11.7 在**旧**机器上按"中位数 + CV"算出"n=5 可分辨 1.2%"；**这台**机器按配对区间算是 **1.99%**。round 4 的 slotA=475 是单次运行偏快 3.5%，比 11.7 记录的"极差 2.0%"整整宽一倍——这台机器的单次跨度本身更大，不是配对统计的问题。

它**不**推翻旧机器上已有的任何数字：一台机器的对照不能否证另一台机器的测量。它说的是**往后**的事——§14.1 的两个锚点（−1.06%、−1.75%）都落在 1.99% 以内，所以在这台机器上按 n=5 去复现它们、或者去测同一档量级的新旋钮，都会落在底噪里。同时值得记一笔：旧机器只量过中位数口径的底噪，从没跑过配对口径的同二进制对照，所以 §12、§13.2、§14.1 的那些 CI 都只有 5 个配对差这一个离散度来源，没有独立参照。

**由此定的规矩：** 这一档（~1%）的效应在 n=5 上量不出来，要么把 n 提上去，要么换更便宜的子项。502.gcc_r 一次约 230 s（520 约 490 s），所以新的旋钮 A/B 全部先在 502 上跑，n 给到 8–10；`run_queue_mincount.sh` 就是按这个排的。

### 11.10 两个把一整轮测量悄悄作废的陷阱（2026-09-13，实际踩到）

**一、`runcpu` 每次调用都重读 config，所以运行中改 config 会改掉剩下的轮次。** `upf_ab.sh` / `control*.sh` 的每一次运行都是一次独立的 `runcpu`，config 不是启动时读一次就完了。在一轮测量进行中往 config 里加旋钮，加进去的那一刻就作用于这一轮剩下的所有运行。

**二、未知的 `-mllvm` 旗标不是警告，是一次失败的链接——而失败的链接会让那一侧继续用上一次的可执行文件。** 这是上面那条为什么严重：

```
ld.lld: error: -mllvm: ld.lld: Unknown command line argument '-prefetch-min-profile-count=0'.
ld.lld: error: -mllvm: ld.lld: Unknown command line argument '-prefetch-allow-line-zero-profile=false'.
...
Build Complete
runcpu finished at 2026-09-13 05:04:58; 3 total seconds elapsed
```

`ignore_errors = 1` 让 runcpu 打完 `Build Complete` 正常退出，返回码是 0，upf 侧因此没有可执行文件。坏的不是"取不到数"——`upf_ab.sh` 的 `one()` 取的是 `ls -t result/*.refrate.txt | head -1`，那一次运行不产生新的结果文件，于是它取到**上一次 base 运行**的文件，把 base 的数字当成 upf 的报了出来（日志里 `# warm-up (discarded): base=482 B=482`，两边同一个数）。**两侧因此看起来完全相同，读起来像一个干净的"无差异"结论。**

这一次还带出第三件事：`one()` 里的 runcpu 没带 `-a run`，SPEC 的默认动作**会按需重建**。所以 config 一改好，下一次运行就顺手把缺的 `upf_opt` 建了出来（exe 时间戳 05:21），后面几轮的 B 侧其实是有效的——同一份日志里既有作废的轮次也有有效的轮次，逐轮核对结果文件的时间戳才分得开。`upf_tools/results/run_trip520.VOID.md` 记的就是这份核对。

**处置：这两个旗标在 config 里不给默认值**，只有 `--define` 给了才发出去，没给时链接行和这两个旋钮存在之前逐字符一样：

```
%ifdef %{mincount}
%   define  mincountflag -Wl,-mllvm,-prefetch-min-profile-count=%{mincount}
%else
%   define  mincountflag -Wl,-mllvm,-prefetch-verbose-dump
%endif
```

关掉的那一侧必须展开成**某个合法旗标**而不是空串——这个预处理器不保证空 `%define` 的行为。`-prefetch-verbose-dump` 本来就在全部 9 条 upf 链接行上，写两遍什么都不改变。这样一来，比 `%{llvm_root}` 里那个编译器更新的旋钮，默认路径上永远不会被发出去。

**由此加进纪律（补 §11.8）：**

7. 有测量在跑的时候不要改 config、不要改正在执行的脚本（bash 是边读边执行的）、**也不要在别的核上编译**——绑核只隔离了 CPU，内存带宽和 LLC 是共享的。同一晚在 0–95 核上跑一次 64 路 ninja，重叠的那一轮 base 运行就废了
8. 新加的 `-mllvm` 旗标在 config 里一律 `%ifdef` 保护，不给默认值
9. A/B 的每一侧都要确认可执行文件的时间戳是这一轮建的；`ignore_errors = 1` 下链接失败不会让 runcpu 退非零
10. `one()` 这类取结果的函数必须要求"结果文件比这次运行新"，否则一次没跑成的运行会把上一次的数字报出来。`control4.sh` / `pair_knob.sh` 已加（返回 `NORESULT`），`paired.py` 会显式丢弃并报出这种轮次；`upf_ab.sh` 还没改

---

## 12. 绑核后重测基线：结论反转（2026-09-11）

用 `upf_ab.sh`（绑单核 383 + 丢弃预热 + ABBA 交替 + 每侧 n=5）重测 base vs upf：

| 子项 | base（5 次） | upf（5 次） | 配对Δ | 95%CI | 同向 | 判定 | §7.3 旧值 |
|---|---|---|---|---|---|---|---|
| 520.omnetpp_r | 506 497 490 504 504 | 515 510 501 506 513 | **−1.75%** | [−2.77%, −0.72%] | 5/5 慢 | **退化成立** | −2.7% |
| 523.xalancbmk_r | 209 208 210 207 210 | 212 212 211 210 212 | **−1.24%** | [−1.92%, −0.57%] | 5/5 慢 | **退化成立** | **+1.0%** ← 方向反了 |
| 502.gcc_r | 222 224 223 223 221 | 223 223 223 224 225 | −0.45% | [−1.49%, +0.59%] | 3/5 慢 | 不构成结论 | +1.1~1.3% |

### 12.1 结论

- **520 的退化是真的**（−1.75%，CI 不含 0，5/5 同向，ABBA 翻转顺序后依然更慢）。幅度比旧的 −2.7% 小，旧值里混着噪声。
- **523 不是赢家，是输家**（−1.24%）。§7.3 记的 +1.0% 方向就是错的。这是本项目"唯一正收益子项"的招牌案例，现在没了。
- **502 不构成结论**。旧的 +1.1~1.3% 落在 CI 内，看不出正负。

**即当前 upf 在这三个最主要的子项上没有任何一个是正收益，两个是确定的退化。** §1 总表和 §7.3 的 geomean +0.5% 不成立。

### 12.2 配对分析 vs 中位数比较

§11.8 定的"小于 1.2% 不下结论"是**非配对**比较中位数的门槛，用在配对数据上过于保守：520 的中位数差只有 1.19%（会被误判为噪声），而配对分析给出 CI [−2.77%, −0.72%]，明确不含 0。

原因是每轮的两次运行在时间上相邻，轮间漂移在差值里抵消。`upf_ab.sh` 已改为输出配对均值 + t 分布 95%CI + 同向轮数，判据是 **CI 是否跨过 0**，不再用固定百分比阈值。

### 12.3 对已有结论的影响

§8（tlbwalk）和 §10（trip-count）判负用的是被污染的数据，**两个结论都要重做**。它们各自减少插入的方向，在"upf 整体是负收益"的新图景下，含义可能完全相反——少插一点反而更接近 base。

下一步应该先回答：**upf 相对 base 的退化，是插入的预取本身造成的，还是别的**。520 上已经验证过 pass 跑但零插入时 `.text` 与 base 逐指令相同（§11.1），所以对 520 而言退化确实来自那 44 条。523 需要同样验证一次。

---

## 13. 523 退化定位到 Layer 3（2026-09-11）

### 13.1 先排除 pass 副作用

523 用 `-prefetch-min-latency=100000` 构建（pass 照常跑、零插入），与 base 的 `.text`
**逐指令完全一致**（733627 条，抹掉 `.llvm.<hash>` 后 `cmp` 无差异）。所以 −1.24%
确实来自那 192 条预取本身。

### 13.2 层级分解与实测

插入数：Layer 3 = 113、Layer 2 = 45、Layer 1 = 30（全开 192，全关 30）。

用 `upf_ab.sh`（绑单核 + 丢弃预热 + ABBA + n=5 配对）：

| 523 配置 | prfm | 配对Δ vs base | 95%CI | 同向 | 判定 |
|---|---|---|---|---|---|
| upf 全开 | 192 | **−1.24%** | [−1.92%, −0.57%] | 5/5 慢 | **退化成立** |
| **Layer 3 关** | **79** | **+0.09%** | [−1.25%, +1.44%] | 2/5 慢 | **与 base 无异** |
| 仅 Layer 1 | 30 | −0.67% | [−1.34%, +0.01%] | 4/5 慢 | 与 base 无异（贴边） |

**去掉 Layer 3 那 113 条，退化消失。** 这是本项目第一次干净地把退化定位到具体路径。

注意"仅 Layer 1"（30 条）反而比"Layer 3 关"（79 条）更差一点，但两者 CI 大幅重叠，
彼此不可区分——只有"全开 vs base"这一条 CI 不含 0。能下的结论就是 Layer 3 被牵连，
不能据此说 Layer 2 有正收益。

### 13.3 为什么这条值得追

Layer 3（Direction A）在各子项的候选占比：523 = 104/127、502 = 411/447、520 = 37/41。
**它是这个 pass 绝大多数插入的来源。** 如果它在多个子项上都是净损，那么
"关掉 Layer 3" 本身就是一个可交付的改进，而不只是一个诊断结论。

Direction A 的检查只有一条：调用点到 load 之间的指令数 ≥ `AvgLatency`
（`UniversalDataPrefetch.cpp` 的 `findPlacement`，`C.L` 对 Layer 3 候选是 nullptr）。
它不问被调用者的循环、不问调用点频率、也不按调用点数量摊薄收益——同一个 callee load
会在**每一个**调用者的调用点各插一条，而 profile 的 count 是所有调用点的总和。
520 的 27 条 `findGateDesc` 就是这么来的（§9.3）。

520 的同一实验见 §14。

---

## 14. 520 不是 Layer 3：两个子项的退化来源不同（2026-09-11）

### 14.1 实测

同一套方法（绑核 383 + 丢弃预热 + ABBA + n=5 配对），B 侧 `--define layer3=false`：

| 520 配置 | 插入 | 配对Δ vs base | 95%CI | 同向 | 判定 |
|---|---|---|---|---|---|
| upf 全开 | 41（chain 37 + loop 4） | −1.75% | [−2.77%, −0.72%] | 5/5 慢 | 退化成立 |
| **Layer 3 关** | **4（全是 loop）** | **−1.06%** | **[−1.99%, −0.14%]** | **4/5 慢** | **退化仍然成立** |
| 零插入（min-latency=1e5） | 0 | — | — | — | `.text` 与 base 逐指令相同（§11.1） |

原始数据 `upf_tools/results/b520.log`。

### 14.2 结论：把 37 条 chain 全部去掉，520 仍然慢 1.06%

两条 CI 大幅重叠，所以**不能**说"关 Layer 3 让 520 好了 0.7 个点"；能说的只有一条：
**Layer 3 不是 520 退化的必要条件。** 523 关掉 Layer 3 就回到 base（CI 含 0），520 不会。

于是 §13.3 里"关掉 Layer 3 是个可交付改进"的推广**不成立**——它对 523 成立，对 520 不成立。
两个子项的退化来源是两回事。

### 14.3 520 剩下的 4 条是什么

`upf_tools/results/520.omnetpp_r.placed.txt`（`reportInsertion` 的输出）里 520 的
41 条插入是 37 chain + 4 loop，**没有一条 Layer 2**。关掉 Layer 3 之后剩的 4 条 loop 里
有 3 条落在同一个位置：

```
placed in _ZNK7cModule12findGateDescEPKcRc for simulator/opp_string.h:75 layer=loop
  count=1161 avg=54 max=837 src=L1:0.910/L2:0.087/L3:0.003 tlbwalk=0.059
  cachemiss=0.003 slowlat=837.0 exposed=48.8
```

同一条 load 被插了 3 次，在 `findGateDesc` 的 gate 名字查找循环里——**正是 §9 认定的
短 trip count 循环**。而它的 profile 形态是：91% 命中 L1、cache miss 份额 0.3%、
`slowlat=837` 完全是 clamp 到 `MaxLatency`（单个最差样本）得到的假值（§2.3 的老问题）。

即：**零插入 = base，4 条插入 = −1.06%，41 条插入 = −1.75%**。剩下那 4 条（主要是
findGateDesc 循环里重复的 3 条）承担了 520 退化的一大半。这和 §9 的判断方向一致，
只是当时用被污染的数据把 §10 的 trip-count 开关判负了。

> **2026-09-13 附注（§11.9）**：本节两行是在旧机器上测的，**没有被推翻**。但新机器的
> 同二进制对照（n=5）给出的配对区间半宽是 **1.99%**，单次运行跨度 3.5%——比旧机器
> 的 2.0% 宽一倍。这两个点估计（−1.06%、−1.75%）都落在新机器这个半宽以内，所以
> **在新机器上按 n=5 重测这两行，量不出来**。要在这台机器上复现或推进 §14 的任何
> 一档结论，n 必须提上去（§11.9 末）。另外这两行的 CI 完全来自 5 个配对差本身——
> 旧机器只量过中位数口径的底噪，没量过配对口径的对照，所以那两个 CI 没有独立的
> 离散度参照。

### 14.4 根因：trip count 不是"不可知"，是被一个假值顶住了（2026-09-13，已修）

§9.3 和 §10 都建立在"短循环的 trip count 不可知"这个前提上。前提是错的：
`estimateTripCount` 以为自己**知道**这些循环的 trip count，值是 **2147483647**。

`getSmallConstantMaxTripCount` 返回的是上界。对"int i; i < n" 这种循环，唯一能给出的
上界来自 int 的取值范围，于是返回 2147483647。它和一个真实测量出来的次数长得一模一样，
下游一律当测量值用，后果是：

- 任何距离都不会"超过循环长度"——`fitDistanceToTripCount` 恒不触发；
- `promoteToEnclosingLoop` 恒不触发；
- `profileTripCount` 挂在 `if (!Known && PrefetchProfileTripCount)` 上，`Known` 非零，
  **`-prefetch-profile-trip-count` 对这类循环从来没被调用过**。

而走到哪一支**只取决于计数器的位宽**：32 位时上界（`int` 是 2147483647，`unsigned` 是
4294967295）放得进 `unsigned`，原样返回；64 位时放不下，返回 0，同一个循环就变成
"完全不可知"。这不是循环之间的区别。

用新加的 `trip=` 诊断在真实 .o 上统计（`upf_tools/results/dump.*.base.txt`），
带距离的插入点里 trip > 2^20 的（实测只出现 2147483646 / 2147483647 / 4294967295
三个值，全部是类型范围）：502 **51/75**，**520 4/4**，523 **22/25**，525 **15/26**。

修法（commit `1b87505f8ef3`）：SCEV 有精确值就用精确值；只在上界小到**仍然是在描述这个
循环**（`-prefetch-max-credible-trip-count`，默认 1<<20）时才采信上界，否则算不可知。
默认开关下**行为完全不变**（8 个子项插入数逐条相同），它只是让后备路径可达。

> §14.4 的旧版说法（"profileTripCount 因为找不到支配它的 annotated 外部 load 才失效"）
> 是错的，已被此节替换。

### 14.5 层级 / 距离 / trip count 的实际分布（2026-09-13）

`dumpall.sh` 逐 .o 跑 pass 得到的分布（计数比 ThinLTO 二进制大，只看分布）：

| 子项 | 总插入 | chain | 带距离的（loop/callee） | 其中 trip=0 | 其中报告距离=256 ※ | 两者都占 |
|---|---|---|---|---|---|---|
| 500.perlbench_r | 173 | 171 | 2 | 2 | 0 | 0 |
| 502.gcc_r | 500 | 425 | 75 | 67 | 2 | **2** |
| 505.mcf_r | 3 | 1 | 2 | 1 | 0 | 0 |
| **520.omnetpp_r** | **45** | **41** | **4** | **4** | **3** | **3** |
| 523.xalancbmk_r | 339 | 314 | 25 | 25 | 0 | 0 |
| 525.x264_r | 80 | 54 | 26 | 15 | 0 | 0 |
| 541.leela_r | 1 | 0 | 1 | 1 | 0 | 0 |
| 557.xz_r | 1 | 0 | 1 | 1 | 0 | 0 |

※ 报告距离=256 **不等于**撞上了 `-prefetch-max-iterations-ahead`：ring buffer 会把
距离向上取到 2 的幂，140 也会被报成 256。实测 5 条里只有 2 条是真的超过上限，
见 §14.6.1。

两条读法：

1. **Layer 3 占了 85%+**，而 chain 的 `dist=0`（插在调用点），所以整个距离/trip-count
   的问题只涉及少数派——但这个少数派恰好就是 520 剩下的那 4 条。
2. **"距离撞上限 + trip 不可知"是个极窄的集合**：全表只有 520 的 3 条和 502 的 2 条。

### 14.6 由此得到的窄规则：撞上限的距离需要一个 trip count

距离超过 `-prefetch-max-iterations-ahead` 时，pass 把它截到上限而不是丢弃，理由是
上限本身被定义为"再远线就会在被读之前被换出"，所以它是**还拿得到的最好距离**——
长循环里有点提前量总比没有强。

循环长度不可知时这个理由不成立，撑着这条预取的只剩两个未知数：一个"任何距离都盖不住"的
延迟（对这些 profile 来说通常就是 slow 份额只有百分之几时 `slowLatency()` clamp 到的
那个最差单样本），和一个可能只有 2 的 trip count。代价这边则是确定的：带 load 的地址切片
为了不 fault 会把下标 clamp 到循环上界，循环比距离短时 clamp 把地址钉在上界，
**每次迭代都在重读、重取同一个最后元素**，外加 add/sub/icmp/select/gep 和那条依赖 load。
520 的 findGateDesc 就是三个这样的循环，循环体只有 6 条指令。

`-prefetch-capped-distance-needs-trip-count`（commit `12b5695a663f`，默认关）。

lit：`capped-distance-unknown-trip.ll`（同一文件里 OFF/ON 两跑互为对照，
把 `distanceWithinReach` 改成恒真后确认 FAIL）。

**实测拿掉了多少（8 个子项逐 .o 对比 `dump.*.capon.txt` vs `dump.*.fix.txt`）**：

| 子项 | 关 | 开 | 差 |
|---|---|---|---|
| 502.gcc_r | 500 | 499 | **−1** |
| 520.omnetpp_r | 45 | 44 | **−1** |
| 500 / 505 / 523 / 525 / 541 / 557 | — | — | 0 |

**只有 2 条，而不是上表里"撞 256"那 5 条。** 原因值得单独记一笔（§14.6.1）。

### 14.6.1 报告里的 `datadist=256` 多数不是撞上限，是 ring buffer 向上取整

`tryIndirectPlacement` 在决定用 ring buffer 时会把距离向上取到 2 的幂：

```cpp
unsigned TripCount = estimateTripCount(C.L);
bool GrowthFits = Up <= MaxAhead && (!TripCount || Up < TripCount);
n = GrowthFits ? Up : (1u << Log2_32(n));
```

`TripCount == 0`（不可知）时 `GrowthFits` 恒真，于是 **140 被放大成 256**，报告里
和真正撞上限的 256 长得一模一样。520 的三条 findGateDesc 全是这一类：原始距离 ≤256，
`distanceWithinReach` 不该拦也确实没拦。被拦下的是第四条
`MACRelayUnitNP::handleIncomingFrame`（iter=4，原始距离真的超过 256）。

**于是 §14.6 的规则不是 520 的答案**：它拿掉 4 条里的 1 条，预期收益约 0.25%，
远在配对法能分辨的范围以下，单独 A/B 没有意义（见 §11.7 底噪）。

顺带一个新问题：trip count 不可知时**向上**取整等于把提前量翻倍，方向正好反了。
不可知的时候应该向下取（128 而不是 256）。这是一条独立的待测改动。

**`-prefetch-ring-round-up-needs-trip-count`（2026-09-13，已实现已测试未测量）。** 条件加在同一行上，默认关：

```cpp
bool GrowthFits = Up <= MaxAhead && (!TripCount || Up < TripCount) &&
                  (TripCount || !PrefetchRingRoundUpNeedsTripCount);
```

测试 `llvm/test/Transforms/UniversalDataPrefetch/ring-round-up-needs-trip-count.ll`：两个函数是同一个 gather `b[a[i]]`、同一份 profile（索引 200 周期、数据 400 周期，调度器要 104 次迭代的提前量），只差循环上界——`@bounded` 数到常量 4096，`@unbounded` 数到参数。

| | 默认 | 开关打开 |
|---|---|---|
| `@bounded`（trip=4096） | 128 | **128** |
| `@unbounded`（trip 不可知） | 128 | **64** |

`@bounded` 两侧相同这一半才是测试的要点：它说明这个开关是**对 trip count 的一个条件**，不是无条件向下取整。检查的是 `%ring_idx = and i64 %ring_counter, 127/63` 和 `%iv_advanced = add i64 %iv, 128/64` 两处——环大小和提前量是同一个数写了两遍，两者对不上就是 miscompile（读到的槽位不是 n 次迭代前写的那个）。

不打补丁时的行为已用未打补丁的 `build_relase/bin/opt` 实测：两个函数默认都取到 128（`OFF` 前缀在未打补丁的二进制上通过），而 `ON` 那条 RUN 行会因为 `Unknown command line argument` 退出 1 —— **测试在不打补丁时 FAIL**。

### 14.6.2 那三条 findGateDesc 要靠 trip count 才能拿掉

`-prefetch-profile-trip-count=true`（现在才真正可达，见 §14.4）在 520 上
45 → 42：拿掉 MACRelayUnitNP 和 3 条 findGateDesc 里的 2 条，剩下的那条
`trip=0`（该 .o 里没有可用的支配 load，估计器给不出数）。

代价是它同时动了 502（−24）、523（−15）、525（−8），而 523 上一次量到 −2%。
所以下一步不是直接开它，而是先解决：**为什么同一条 load 被插 3 次**（§14.7），
以及**能不能只在"带 clamp 的切片 + 距离远大于 profile 给出的 trip count"这个交集上
用 profile trip count**，把附带伤害限制住。

### 14.7 "同一条 load 被插了 3 次"是误读：那是三个不同的循环（已证伪）

三行 `placed` 的函数名、文件行号、profile 完全相同，看上去像去重失效。不是。
把 `cmodule.o` 跑一遍 pass 再看 `print<loops>`：

```
Loop info for function '_ZNK7cModule12findGateDescEPKcRc':
Loop at depth 1 containing: %43<header>,%48<exiting>,%54<latch><exiting>
Loop at depth 1 containing: %57<header>,%62<exiting>,%69<latch><exiting>
Loop at depth 1 containing: %72<header>,%77<exiting>,%84<latch><exiting>
```

三条 `llvm.prefetch` 分别落在 %43 / %57 / %72，**一个循环一条**。
`findGateDesc` 本来就有三个并列的线性查找循环，三条 load 都是同一个
`opp_string.h:75`（内联进来的名字比较）的三份拷贝，所以行号一样。

**假说 #8 证伪。** 代价不能靠"去重"降到三分之一——这里要付的就是三个循环的钱。
`bitmap_ior_into`（handoff §8.3）那次是真的重复，两件事不同。

诊断建议：`reportInsertion` 现在打了 `dist/iter/trip`，还应该打 TargetLoop 的 header，
否则"同函数同行"的多条插入无法区分。

### 14.8 profile trip count 到底动了哪些插入点（2026-09-13）

按 (函数, 行, layer) 多重集对比 `dump.*.fix.txt` 与 `dump.*.fixtrip.txt`，
只数**真正减少**的条目，并按是否带 `datadist=`（即是否走 `tryIndirectPlacement`
的带 clamp 切片）分类：

| 子项 | 关 | 开 | 净减 | loop/indirect | loop/plain | chain |
|---|---|---|---|---|---|---|
| 502.gcc_r | 493 | 470 | 25 | 21 | 3 | 1 |
| 523.xalancbmk_r | 333 | 320 | 14 | **14** | 0 | 0 |
| 525.x264_r | 78 | 70 | 8 | 2 | 6 | 0 |
| **520.omnetpp_r** | **45** | **42** | **3** | **3** | 0 | 0 |

结论：这个估计器几乎只作用在 **loop 层 + 带 clamp 的间接切片**上——正好是
§14.6 论证里代价最确定的那一类。它不是一个广谱开关，收窄的空间比原先以为的小。

§10.2 判它负（523 −2%）的那次测量，是在估计器**对 32 位循环根本跑不起来**的时候做的
（§14.4），而且方法未绑核（§11.3）。该结论作废，需要重测。

### 14.9 Layer 3 的闸门量错了：`InsnsBetween` 的两项都不是提前量（2026-09-13）

Layer 3 / DirectionA 占全部插入的 85%+，而且恒为 `dist=0`。它**没有距离模型**，
唯一控制它的是一道"指令间隔"闸门（`findPlacement`，DirectionA 臂）：

```cpp
    unsigned MinInsns = PrefetchCallChainMinInsns;
    if (MinInsns == 0)
      MinInsns = C.Profile.AvgLatency;

    unsigned CallerInsns = countInsnsBefore(C.CallSite);
    auto It = CachedInfo.FuncInsns.find(Callee);
    unsigned CalleeInsns = (It != CachedInfo.FuncInsns.end()) ? It->second : 0;
    unsigned InsnsBetween = CallerInsns + CalleeInsns;
    ...
    if (InsnsBetween < MinInsns) { ++NumSkippedDistance; return P; }
```

闸门想问的是"预取到 load 取这条 line 之前来不来得及落地"。但：

1. **预取插在 call 之前**（`generatePartialInlinePrefetch` 的 `L == nullptr` 分支：
   `Instruction *InsertPt = C.CallSite;`）。而 `countInsnsBefore` 数的是
   **call 在自己那个基本块里前面的指令数**——这些指令在预取发出**之前**就已经跑完了，
   一条提前量都不提供。（顺带：它连前驱块都不数，注释自己写着 "simplified"。）
2. `CalleeInsns` 是 `precomputeDelinquentInfo` 里 `Count += BB.size()` 累出来的
   **整个 callee 的静态指令数**，跟 load 所在的路径无关。delinquent load 落在
   callee 入口块的函数，会被记上它永远不会进的每一条 switch 臂的指令数。

两项都是**高估**，而且方向一致。这是第三次遇到同一个反模式：**一个不度量所求之物的量，
被当成度量了它**（前两次是 §14.4 的 type-range trip count、§14.6.1 的 ring 向上取整）。

诚实的量：DirectionA 的提前量是 callee 在到达 load 之前**必然**执行的指令数——
load 所在块里它前面的指令，加上**支配** load 所在块的那些块的大小。支配块在 load 执行时
必然已经跑过；其余块可能被跳过，记上它就是记上一段可能拿不到的提前量。循环绕回来的块
只记一次，所以这是个**下界**——对一道"来不来得及"的闸门来说，正是该偏保守的那一侧。

已实现（**未构建、未测量**）：

- `countGuaranteedLeadInsns(Callee, Load)`：上面那个下界，走 callee 自己的支配树
  （新增 `getCalleeDT`，复用已有的 `CalleeAnalysisCache`）。
- `-prefetch-call-chain-honest-lead`（默认 **false**）：为真时用它替换 `InsnsBetween`。
- `reportInsertion` 对 DirectionA 无条件打印 `lead=<下界>`，**与开关无关**。
  这样**一次**构建（开关关着）就能拿到全部 chain 插入点的提前量分布，
  阈值按实测数据定，而不是猜。
- lit 测试 `call-chain-honest-lead.ll`：`@early` 五十一条指令的 callee，
  其中只有两条在入口块的 delinquent load 之前；`@late` 同样的指令数但排在必经之路上。
  关开关两条都插，开开关只剩 `@late`。

⚠️ 还没有任何一个数字：既没跑 lit，也没在语料上统计 `lead=` 的分布。
`-fsyntax-only` 通过，仅此而已。机器正在跑 §14.6.2 的测量，不能抢 CPU。

### 14.10 520 剩下那四条的解剖：不是"该不该插"，是"插到哪里去了"（2026-09-13）

§14.3 只记了这四条是什么。把 `dump.520.omnetpp_r.fix.txt` 的字段摊开看：

```
layer=loop count=1161 avg=54 max=837
src=L1:0.910/L2:0.087/L3:0.003/dram:0.000/remote:0.000
tlbwalk=0.059 cachemiss=0.003 slowlat=837.0 exposed=48.8
dist=0 datadist=256 iter=9 trip=0        ← simulator/opp_string.h:75，三条一样
```

三件事同时成立：

1. **它 91% 命中 L1，cache miss 占 0.3%，DRAM 占 0。** 按这个分布算加权延迟是
   `0.91·4 + 0.087·15 + 0.003·50 ≈ 5.1` 周期，而 profile 的均值是 **54**。
   分布和均值差了十倍，差额只能来自那 **5.9% 的 page walk**：
   `0.059 × 800 ≈ 47`。也就是说这条 load 确实平均等了约 50 周期，
   但**等的是地址翻译，不是数据**——`max=837` 那一次也是一次 walk。
2. **`slowlat=837` 是 clamp 出来的**，取自 1161 个样本里最差的那一个。
   `exposed = 0.059 × (837−4) = 48.8`，恰好贴着 `avg−4 = 50` 的上界，
   所以这个数**不是**被 clamp 放大的（clamp 只会把它往下压）。
   admission 在这里没有说谎：这条 load 平均确实有 ~50 周期可挡。
3. **距离才是问题。** `iter=9`、`datadist=256` ⇒ 提前量 `256 × 9 = 2304` 周期，
   而 `trip=0`（`fix` 构建，honest trip count，所以是真的未知）。
   `opp_string.h:75` 是 gate 名字的逐字符比较，循环次数就是字符串长度，
   量级是 10~30。**预取的地址在字符串末尾之后 256 个元素处**，
   每次迭代都发一条，而且每条都可能踩到一个未映射的页——
   一条为了省 page walk 插的预取，自己去走了一次野地址的 page walk。

所以 §14.1 的 `layer3=false` 仍然慢 1.06%，最可能的成因不是"插错了 load"，
而是"距离离谱"。这正是 `fitDistanceToTripCount` / §14.6 的规则该拦住的东西，
而在 §14.4 修好之前它们全是死代码。正在跑的那轮 A/B（`layer3=false + tripcount=true`）
测的就是这个：profile trip count 让这三条的 trip 变成有限值之后它们会被拿掉。

⚠️ 第 3 点里"循环次数是 10~30"是**推断**（源码是字符串比较），没有实测计数。
第 1、2 点是 dump 里的实测字段。

### 14.11 `-prefetch-min-exposed-stall` 是一个现成的、分级的收紧旋钮（2026-09-13）

`isDelinquentLoad` 的两道闸门是 `slowlat >= -prefetch-min-latency`（配置里 15）
和 `exposed >= -prefetch-min-exposed-stall`（默认 `L1LatencyCycles = 4`）。
第二道是唯一给"多久一次"设下界的地方，而 4 周期就是一次 L1 命中的代价——
等于说"只要平均每次访问比 L1 命中多等一条指令的时间，就值得插一条预取"。

把 `fix` 那批 dump 里每条**已插入**预取的 `exposed=` 统计出来（1142 条）：

| 子项 | n | ≥4 | ≥8 | ≥12 | ≥16 | ≥20 | ≥30 | ≥50 | ≥100 |
|---|---|---|---|---|---|---|---|---|---|
| 500.perlbench_r | 173 | 173 | 109 | 92 | 75 | 47 | 35 | 3 | 3 |
| 502.gcc_r | 500 | 497 | 390 | 287 | 230 | 199 | 149 | 61 | 8 |
| 505.mcf_r | 3 | 3 | 3 | 3 | 3 | 3 | 3 | 2 | 0 |
| 520.omnetpp_r | 45 | 45 | 42 | 41 | 36 | 32 | 26 | 8 | 7 |
| 523.xalancbmk_r | 339 | 339 | 236 | 192 | 185 | 169 | 152 | 137 | 1 |
| 525.x264_r | 80 | 80 | 70 | 52 | 34 | 34 | 32 | 20 | 9 |
| 541.leela_r | 1 | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| 557.xz_r | 1 | 1 | 1 | 1 | 1 | 1 | 1 | 0 | 0 |
| **合计** | **1142** | **1139** | **852** | **668** | **564** | **485** | **398** | **231** | **28** |
| **保留比例** | | 100% | 75% | 58% | 49% | 42% | 35% | 20% | 2% |

优点：**旋钮已经存在**，不需要改 pass，也不需要新的 lit 测试；
它是单变量、分级的，正好符合 §11.5 的测量纪律。已把 `%{minexposed}`
（默认 4，即当前行为）加到 cfg 的 9 条 upf 链接行上，可以直接
`--define minexposed=20` 做 A/B。

⚠️ 这只是**静态条数**的分布，不是收益预测。§3.2 的教训仍然有效：
不能从插入点分布推断动态代价。它的用处是说明这个旋钮的**分辨率**够用——
20 这一档会动到 1142 条里的 657 条，远不是一个测不出来的效应。

### 14.12 profile 的键在 line 0 上会塌成一个桶，而那个桶会被当成一条 load（2026-09-13，已修）

从 505.mcf_r 的覆盖率问题查起，发现的是一个跟 mcf 无关、贯穿全部 9 个 profile 的
键值缺陷。

#### 现象

`treeup.o` 用 `opt -passes='universal-prefetch-annotate'` 标注出来之后，
`update_tree` 里 **6 条不同的 load 带着同一个 `!load_prof` 节点**：

```llvm
%1  = load i64, ptr %temp.0.sink253, !dbg !88,  !load_prof !115
%father.2238 = load ptr, ...            !dbg !88,  !load_prof !115
%.pre        = load ptr, ...            !dbg !145, !load_prof !115
%9  = load i64, ptr %flow,              !dbg !175, !load_prof !115
%15 = load i64, ptr %flow85,            !dbg !217, !load_prof !115
%20 = load i64, ptr %flow100,           !dbg !232, !load_prof !115
!115 = !{i64 86, i64 58, i64 487, i64 79, i64 1, i64 6, i64 0, i64 0, i64 3}
```

`!88 !145 !175 !217 !232` 全都是 `!DILocation(line: 0, scope: ...)`。

#### 机理

键是 `FunctionSamples::getOffset(DL) = (line - subprogram_line) & 0xffff`
（`llvm/lib/ProfileData/SampleProf.cpp:240`）。`line = 0` 不是某一行，它是
"这条指令不对应任何源码行"——位置被丢掉或者两个位置被合并之后剩下的东西。
代进去得到 `65536 - SPline`，**一个函数一个、所有这类指令共享的巨大 offset**。

而这件事在 profile 的两侧同时发生：

- **写侧**：`llvm-profgen` 按地址聚合（`Stats[Addr]`），但落盘时
  `FS.addLoadProfile(LineOffset, Disc, Entry)` 是按键**合并**的
  （`SampleProf.h:1149`，count 加权平均 latency、取 max 的 MaxLatency、累加 Src）。
  DWARF 确实说 line 0——`llvm-symbolizer --obj=mcf_r_base.upf_base 0x16AF4`
  给的是 `spec_qsort.c:0:48`，所以这不是 profgen 的 bug，是 codegen 丢了归属。
- **读侧**：`LoadProfileAnnotator::resolve` 拿 load 自己的 `DL` 算同一个键，
  于是**把那一个桶发给函数里每一条丢了位置的 load**。

`update_tree` 的 6 条 IR load 对应写侧 6 个不同的 PC，合并成一条
`Count=86 AvgLat=58 MaxLat=487`；然后这 86 个样本被**分别**发给 6 条 load，
每条都按"我有 86 个样本、平均等 58 周期"被评估。

#### 规模（`llvm-profdata show --sample`）

识别这些桶有个麻烦：桶在 `65536 - SPline`，而 profile 里没有 subprogram 行号，
所以固定阈值两头都判错——perlbench 的 `S_hv_auxinit` 在第 2043 行，它的桶在
63493；而 gcc 有机器生成的文件，单个函数真能跨 18000 行（语料里最大的**真实**
offset 就是 18223）。所以改用形状判：一个函数里，桶是远高于所有真实 offset 的
孤立离群点，而真的很长的函数其条目是铺开的。下表用"顶端 offset 比次高的 4 倍
还多 500 才算"，并与固定阈值 20000 互相校验——两法的样本占比差不到 0.2 个
百分点（gcc 条目数 1516 vs 1605），所以这个量级是稳的。

| 子项 | 条目数 | 样本数 | line 0 条目 | line 0 样本 | 最大单桶 | 出现在几个函数 |
|---|---|---|---|---|---|---|
| 500.perlbench_r | 3737 | 3198837 | 178 (4.8%) | 628764 (**19.7%**) | 540297 | 178/481 |
| 502.gcc_r | 22454 | 1933101 | 1516 (6.8%) | 224453 (11.6%) | 10519 | 1515/4564 |
| 505.mcf_r | 69 | 958899 | 6 (8.7%) | 186626 (**19.5%**) | 184712 | 6/9 |
| 520.omnetpp_r | 434 | 553552 | 22 (5.1%) | 12980 (2.3%) | 2404 | 22/189 |
| 523.xalancbmk_r | 1117 | 1480357 | 67 (6.0%) | 24563 (1.7%) | 17201 | 67/527 |
| 525.x264_r | 1410 | 1377248 | 73 (5.2%) | 99886 (7.3%) | 22863 | 73/204 |
| 531.deepsjeng_r | 650 | 729663 | 30 (4.6%) | 122103 (**16.7%**) | 27229 | 30/50 |
| 541.leela_r | 321 | 983837 | 36 (11.2%) | 114503 (11.6%) | 15658 | 36/123 |
| 557.xz_r | 150 | 333723 | 9 (6.0%) | 41675 (12.5%) | 23236 | 9/20 |

`funcs` 列的分子等于 line 0 条目数，即**每个受影响的函数正好一个桶**——
正是"一个函数一个 line 0 键"该有的样子。

mcf 的那个最大桶是 `spec_qsort off=65421`，**16 个 PC 合成一条 184712 样本的条目**，
占整个子项样本的 19.3%；`update_tree off=65506` 是 6 个 PC 合成 86 个样本。
写侧日志（`upf_profiles/raw/*/profgen.out` 的 `[SPE]` 行）可以直接数出来：

```
spec_qsort off=65421 at 0x16AF4 lat=8 count=10930 src={10842,88,0,0,0} tlbwalk=22
spec_qsort off=65421 at 0x16F2C lat=8 count=5208  src={5208,0,0,0,0}   tlbwalk=16
... 共 16 条
```

#### 这不是只是难看，它真的在插预取

语料里（`dump.*.base.txt`）**18 条已插入的预取是由 line 0 桶驱动的**：
500.perlbench_r 10 条、502.gcc_r 6 条、523.xalancbmk_r 2 条。这 18 条是按
"报告出来的 load 位置是 `:0`"筛的，然后**逐条回到 profile 里核对过条目确实是
line 0 桶**（`S_hv_auxinit 63493`、`df_insn_refs_collect 61982`、
`calc_idoms 65042`、`validate_arg 54597`、`scanStartTagNSERb 63425`、
`XPathMatcher::startElement 65389`），不是只看行号猜的——因为漂移匹配
本来是可以把一个**真实**行号的条目派给一条 line 0 的 load 的，那种情况
不在此列，本次也没遇到。看它们长什么样：

```
placed in Perl_hv_scalar          for hv.c:0 layer=chain count=12 avg=17 exposed=4.8
placed in Perl_hv_riter_set       for hv.c:0 layer=chain count=12 avg=17 exposed=4.8
... perlbench 那 10 条全是同一条 load、10 个不同的 caller
placed in fold_call_expr          for builtins.c:0 layer=chain count=4 avg=234
    src=L3:1.000 tlbwalk=1.000 cachemiss=1.000 slowlat=234.0 exposed=230.0
placed in fold_builtin_call_array for builtins.c:0 ... 同一条
placed in fold_call_stmt          for builtins.c:0 ... 同一条
placed in df_insn_refs_verify     for df-scan.c:0 layer=chain count=127 slowlat=274.0
placed in verify_dominators       for dominance.c:0 layer=chain count=643 slowlat=379.0
```

四点值得单独记下来：

1. perlbench 那 10 条是**一个** 6 样本的假条目，经 Layer 3 被 10 个 caller 各插一条。
   `exposed=4.8` 刚好越过默认闸门 4.0。
2. 但报告里写的是 `count=12`，而 profile 里那一条是
   `S_hv_auxinit 63493: Count=6 AvgLat=17 MaxLat=33 TlbWalk=1`（63493 = 65536−2043）。
   12 是怎么来的：`S_hv_auxinit` 里有**两条** line 0 load，各自都拿到了这同一个
   6 样本的桶，然后 cache line 去重（`UniversalDataPrefetch.cpp:2771`）
   把两者当成两次独立访问做了 `Merged.Count = 6 + 6`，`TlbWalkCount` 按比例放大到 2
   （`tlbwalk=2/12=0.167`，和报告一致）。
   **同一批样本被发两次，再被加起来当成两倍的访问频率。** 这是复制效应的二阶后果：
   去重那段代码的"两条 load 的 count 可以相加"前提，只有在两条 load 的 count 确实
   来自不同样本时才成立。
3. `builtins.c:0` 那三条给出 `exposed=230.0`——全语料最极端的准入分数——
   而它的源头是**一个样本**：`validate_arg 54597: Count=1 AvgLat=234 MaxLat=234
   Src={0,0,1,0,0} TlbWalk=1`（54597 是 line 0 桶；`validate_arg` 被内联进
   `fold_builtin_n`，所以 owner 报的是后者，entry 是靠 `resolve` 的叶子名
   兜底路径找到的）。`count=4` 是去重把四条同 cache line 的候选加起来的读数，
   但 `src=L3:1.000 tlbwalk=1.000` 不是放大出来的——一个样本的比例只能是 0 或 1，
   而准入早于去重。追溯与更正见 §14.13，闸门见 §14.14。
4. `df_insn_refs_verify` / `verify_dominators` 是 gcc 的 `-fchecking` 检查函数，
   正常跑根本不执行。给它们插预取的依据是一个"这个函数里所有查不到行号的 PC"的桶。

这是同一个反模式的第四例（前三例见 §14.9）：**一个不度量它被当作度量的那个东西的量，
被照着字面读了**。这里被当成"这条 load 的行为"的，是"这个函数所有丢了位置的指令的行为之和"。

#### 修法

`-prefetch-allow-line-zero-profile`（默认 **false**，即拒绝）。两处：

- `LoadProfileAnnotator::resolve`：`DL->getLine() == 0` 直接返回 `nullptr`。
- `matchDriftedProfiles`：收集循环各行 offset 时跳过 line 0。这一处是必须的——
  `resolve` 不再认领之后，那个桶变成"无人认领的 entry"，正是漂移匹配要找的东西；
  而漂移匹配**按 count 最大挑**，line 0 桶又常常就是函数里最大的那个，
  不挡住它就等于从后门把它塞回来。

默认取 `false`（拒绝）而不是像 tlbwalk / trip count 那两个拒绝启发式一样默认关，
理由是这两者性质不同：那两个是"该不该插"的判断，这个是"这个键根本不指向任何一条 load"。
旋钮保留下来只是为了能把"照着它插"这件事的代价测出来。

新测试 `llvm/test/Transforms/UniversalDataPrefetch/line-zero-profile.ll`：
`@line_zero`（load 自己在 line 0，直接命中键）和 `@drifted_to_line_zero`
（load 有真行号、地址算术在 line 0，走漂移匹配进来）。两条 RUN 行，
第二条开 `-prefetch-allow-line-zero-profile=true` 期望两条都插——
这是防止测试因为"profile 压根没匹配上"而空过的正对照。

#### 没做的部分

写侧（`llvm-profgen`）仍然会写出 line 0 条目。读侧挡住之后 pass 不会再动它，
所以这只影响 profile 的体积和诚实度。判断需要的信息其实就在那一行上——
`ProfiledBinary::symbolize`（`ProfiledBinary.cpp:950`）写的是
`(CallerFrame.Line - CallerFrame.StartLine) & 0xffff`，`CallerFrame.Line == 0`
在这里是直接可读的。不顺手的是它之后：这个函数是 profgen 所有路径共用的
（下一行 `UseProbeDiscriminator` 分支也在这里），而 load profile 的聚合在别处，
要把"这一帧的行号是 0"传过去就得在 `LineLocation` 之外另开一条通路。
加上下面那一段的理由（改对了也没有覆盖率收益），留作后续。

另外，这些样本被拒绝之后就是**丢掉**，不是被还给真正的 load——mcf 有 19.5%、
perlbench 有 19.7%、deepsjeng 有 16.7% 的样本就此不可见。
理论上可以按 DWARF 行表里"前一条非 0 行"去回收（`perf annotate` 就是这么做的），
但那是在猜，而这个 pass 栽过的每一个坑都是"照着一个猜出来的数字动手"。

而且——**就算写侧把它们归对了，读侧也接不住**。这不是懒得做的问题，是键本身的问题：
pass 认 load 靠的是那条 load 自己的 DebugLoc 偏移，而这些样本对应的 IR load
恰恰就是**丢了位置**的那些（line 0 的两侧是同一批指令）。
写侧写出一个"某条真实行号上的 load 很慢"的条目，读侧在那一行上找不到 load；
IR 里那条 load 报的还是 line 0，还是没有键。
所以这 12%~20% 的样本对本 pass 的覆盖率来说是**结构性不可达**的，
不管写侧怎么改——除非换一套不依赖行号的键。

那套键是现成的：pseudo-probe（`UseProbeDiscriminator`，
`ProfiledBinary.cpp:952` 那个分支就是它）。探针 ID 是编译期插进去、
在优化中被维护的，正是为了不受行号漂移影响。代价是它目前只到**基本块**粒度，
要键到一条 load 还得加"块内第几条访存"之类的东西，
而且要求两侧都用 `-fpseudo-probe-for-profiling` 重新采样一遍。
这是"profile 键"这一类问题（§14.12 这一节、以及向量化后 DebugLoc 漂移那一条）
唯一的正解方向，但它是一个独立的、比本 pass 大的工程。先记下来。

#### A/B 通路

`%{linezero}`（默认 false，即修法生效）已接到 9 条 upf 链接行上，
`--define linezero=true` 恢复旧行为。这是一个**两侧都开 upf** 的对比，
`upf_ab.sh`（upf vs base）测不出来，`pair_def.sh` 测得出但每一轮都要重链接；
为此给 cfg 加了 `%{tag}`：`--define tag=<word>` 把该侧的 label 改成 `upf_<word>`，
于是两侧各有自己的 build 目录和可执行文件，各只构建一次。
新脚本 `upf_tools/scripts/pair_knob.sh BENCH N tagA "defA" tagB "defB"`
按 §11.8 的纪律（暖机丢弃、ABBA、n≥5、配对 CI）跑这种对比：

```
bash upf_tools/scripts/pair_knob.sh 500.perlbench_r 5 l0on "--define linezero=true" l0off ""
```

该拿 500.perlbench_r 先测：全语料 1142 条插入里这个修法去掉 18 条，
而 perlbench 一家就占 10 条（172 条里的 5.8%），其余子项的改动量都在噪声以下。

#### 顺带：505.mcf_r 的覆盖率缺口，不是闸门太严

mcf 的 profile 只标了 6 个函数 / 173 条 load，全子项只有 3 条插入
（`pbeampp.c:132 dist=35`、`pbeampp.c:105 datadist=32 trip=60`、`psimplex.c:176 layer=chain`），
`update_tree` 有 18 条 profiled load、其中至少 4 条按手算是 delinquent
（`!115` exposed≈33.7、`!128` ≈28.7、`!119` ≈16.3、`!258` ≈12.4），却一条都没插。

原因是指针追逐，而且是**最坏的那一种**：

```llvm
RECURSION:
  %temp.0.sink253 = phi ptr [ %temp.0, %ITERATION ], [ %iminus, %if.end ]
  %1 = load i64, ptr %temp.0.sink253            ; offset 0
  %child = getelementptr i8, ptr %temp.0.sink253, i64 16
  %2 = load ptr, ptr %child                     ; offset 16
ITERATION:
  %temp.0 = phi ptr [ %2, %RECURSION ], [ %3, %if.end20 ]
if.end20:
  %sibling = getelementptr i8, ptr %father.1227, i64 32
  %3 = load ptr, ptr %sibling                   ; offset 32
```

这正是 `matchCarriedPhi` 明确拒绝的形状（递归 PHI）。而且就算实现了 D=1 的递归 PHI
情形也拿不到收益：这四条 delinquent load 的偏移是 0/16/24/32，**落在同一个节点的
头 64 字节里**（节点约 96 字节，数组分配，最坏跨两条 cache line），
一次取节点就把它们全覆盖了；而下一个节点的地址就是 `%2`/`%3` 本身——
要提前取它，得先把它读出来，那就是这个预取本来要藏起来的那次访问。
**D 跳需要 D 次解引用**，这里没有任何东西可以藏。

所以 mcf 这 4 条的"没插"是对的，不是闸门太严。想在 mcf 上拿到收益得靠别的东西
（推测式多跳、或者让 `spec_qsort` 那 18.5 万个样本重新变得可见），不在当前路线上。

### 14.13 cache line 去重的"按份数放大"是保持比例的恒等变换；真正的缺口是缺一道最小样本数闸门（2026-09-13，已澄清）

> 2026-09-13 更正：本节初稿的判断（"等于凭空造数据"）**是错的**，见下面
> "更正"一段。放大不改变模型算出的任何一个量。留下溯源过程，因为它指向的
> 那个真实缺口（最小样本数闸门，§14.14）就是从这里找出来的。


§14.12 里 `builtins.c:0` 那三条的溯源逼出了另一个独立缺陷。
`dedupSameCacheLine`（`UniversalDataPrefetch.cpp:2767` 起）在合并两条同 cache line
的候选时这么写：

```cpp
Merged.Count = Covered->Profile.Count + C.Profile.Count;
Merged.AvgLatency = Slower.AvgLatency;
Merged.MaxLatency = std::max(...);
if (Slower.Count) {
  for (unsigned I = 0; I < NumDataSources; ++I)
    Merged.SourceCounts[I] = Slower.SourceCounts[I] * Merged.Count / Slower.Count;
  Merged.TlbWalkCount = Slower.TlbWalkCount * Merged.Count / Slower.Count;
}
```

意图在它自己的注释里，而且是合理的：留下来的那条预取要替两次访问服务，
所以频次取和；而**分布**不能把两条汇总——那会用快的那条的命中去稀释慢的那条的尾部，
把距离往回拉。所以取慢的那条的分布。

问题在"restated against the pair's count"这一步：它把慢的那条的**份数**按
`Merged.Count / Slower.Count` 等比放大。`Slower.Count` 很小的时候这就是造数据。
实测的那条链：

```
profile:    validate_arg 54597: Count=1 AvgLat=234 MaxLat=234 Src={0,0,1,0,0} TlbWalk=1
合并之后:   count=4 avg=234 max=234 src=L3:1.000 tlbwalk=1.000 cachemiss=1.000
            slowlat=234.0 exposed=230.0
```

一个样本、恰好落在 L3、恰好带一次 page walk，被 `×4/1` 放大成
"四次访问全部走 L3、每次都 page walk"。于是：

- `slowShare()` = max(L3+DRAM+REMOTE, tlbWalkShare) = **1.000**
- `slowLatency(4.0)` = (234 − 0×4)/1 = 234，不需要 clamp 也是 234
- `exposedStall` = 1.000 × (234 − 4) = **230.0**，全语料最高

也就是说，这条候选拿到的准入分数是"确定每次都从 L3 取、确定每次都走页表"，
而观测只有一次。

**更正：放大这一步不是它的来源。** 把 `SampleProf.h:355` 起的两个分母摊开看：

- `sourceShare(L)` = `SourceCounts[L] / attributedCount()`，分母是 `SourceCounts` 之和；
- `tlbWalkShare()` = `TlbWalkCount / Count`。

去重把 `SourceCounts` 全体和 `TlbWalkCount` 都乘 `M/S`、同时把 `Count` 设成 `M`。
于是 `sourceShare` 的分子分母同乘 `M/S` 相消，`tlbWalkShare` 变成
`(TlbWalk·M/S)/M = TlbWalk/S`——**两个 share 都和合并前逐位相同**（只差整数截断）。
`slowShare`/`slowLatency`/`exposedStall` 全部由 share 与 `AvgLatency`/`MaxLatency` 决定，
所以模型算出来的每一个量都不变。这段放大正是为了在 `Count` 改成两条之和以后
仍保持慢的那条的比例——注释里"restated against the pair's count"说的就是这件事，
它是个**恒等变换**，不是造数据。不做放大才会出错（份数不动而分母变大＝稀释）。

那么 `exposed=230.0` 是哪来的？是那条 profile 条目**本身**：
`Count=1 Src={0,0,1,0,0} TlbWalk=1` 自己就给出 `slowShare=1.000`。
一个样本的任何比例只能是 0 或 1。而准入（`isDelinquentLoad`）发生在候选收集时，
**早于**去重（`dedupCacheLines` 在 2654，准入在 2430/2514 之前），
所以这条候选是凭合并前那一个样本过的闸，去重之后的 `count=4` 只影响 dump 的读数
和热度排序，没有参与准入。

因此这里剩下的是两件小事，不是一个缺陷：

1. **可读性**：dump 打印的是合并后的数，`count=4` 会被误读成"四个样本"
   （我自己就误读了一次，见 §14.12 的更正）。已加一行 `[Prefetch] dedup ...`
   报告 `counts=A+B avgs=.../... slower=S scale=M/S`，
   lit 测试 `cache-line-dedup.ll` 里钉住。dump-only，不改行为。
2. **热度排序**：`Merged.Count` 取和参与 §14.9 的排序，这是对的
   （一条预取替两次访问服务，它的频次就是两者之和）。

真正的缺口是原来那句话的后半段：`validate_arg` 这种"一两个样本 + 恰好命中 L3
+ 恰好一次 page walk ⇒ share=1.0 ⇒ 极高 exposed"的形状，
**不依赖去重就能出现**，而 §14.11 的 `-prefetch-min-exposed-stall`
收紧旋钮拦不住它——它的 exposed 是 230，比任何阈值都高。
要拦的是 `Count` 本身，那是一道当时没有的闸门；§14.14 补上。

### 14.14 最小样本数闸门 `-prefetch-min-profile-count`（2026-09-13，已实现未测量）

§14.13 末尾记的那个缺口：现有的每一个旋钮都是对**比例**设阈值，
而小样本条目的问题恰恰是它的每个比例都是 0 或 1。补上的是对 `Count` 本身的下界。

**为什么别的旋钮拦不住。** 准入链上的三问——到了哪一级、等了多久、走不走页表——
读的都是 `SourceCounts[i] / Count` 和 `TlbWalkCount / Count`。
`Count=1` 时这些商只能取 0.000 或 1.000，于是 `Count=1 Src={0,0,1,0,0}` 这条
必然报出 `slowShare=1.000`，`exposedStall = 1.000 × (AvgLat − 4)`，
即"只要那一次访问慢，这条 load 就每次都慢"。它不是勉强过线，
而是以全语料最大的余量过线（§14.13 的 `exposed=230.0`）。
`-prefetch-min-latency` / `-prefetch-min-exposed-stall` 越收紧，
这类条目相对真实条目的排序**越靠前**。

**这道闸门会碰到多少插入点。** 在 `fix` 那一版 dump 上按 `[Prefetch] placed` 的
`count=` 字段统计：

| 子项 | 插入点 | count<5 | count<10 | count<20 |
|---|---|---|---|---|
| 500.perlbench_r | 172 | 23 (13.4%) | 24 (14.0%) | 46 (26.7%) |
| 502.gcc_r | 499 | 116 (23.2%) | 143 (28.7%) | 182 (36.5%) |
| 523.xalancbmk_r | 336 | 5 (1.5%) | 10 (3.0%) | 28 (8.3%) |
| 525.x264_r | 78 | 12 (15.4%) | 12 (15.4%) | 20 (25.6%) |

⚠️ 这是个**下界**，两个方向都要说明：

1. 准入发生在候选收集时（`isDelinquentLoad` 在 2430 / 2514 / 2654 之前），
   去重（`dedupCacheLines`，2654）在准入**之后**。dump 打印的是合并后的数，
   所以一条 `count=12` 的插入点可能是两条各 6 样本的条目——闸门读的是合并前的 6，
   它们会被 10 的下界拦下，而表里把它算在了 `<20` 而非 `<10`。
2. 被拦下的候选不会转成"拦下 N 条插入"：同一个循环里还有别的候选，
   预算和 miss density 都会跟着变。要的数只能从开着闸门的一次 dump 里读。

**改动。** `isDelinquentLoad` 顶上一句，紧跟在既有的 `!P.Count` 之后：

```cpp
  // Below the floor the entry is one or two accesses, and the questions asked
  // of it next -- was it slow, how slow, was it the walk -- are each a share of
  // that. A single DRAM sample answers all of them at 1.000, which is not the
  // load's behaviour but the only value the arithmetic can return.
  if (P.Count < PrefetchMinProfileCount)
    return false;
```

默认 `0`，即"任何非零 count 都收"——和这行不存在时完全一致。
放在 `isTranslationBound` 之前：那一问本身就是个比例，对小样本条目问它没有意义。

**测试。** `llvm/test/Transforms/UniversalDataPrefetch/min-profile-count.ll`：
三个函数共用同一个分布（234 周期、全部 L3），只有样本数不同（1 / 4 / 10000），
三条 RUN 分别是默认、`=2`、`=5`。`=2` 只拿掉 1 样本那条而留下 4 样本那条，
这一条是用来说明闸门是"对 count 的阈值"而不是"拒绝小条目"。

打补丁前用旧 `opt` 验证过：默认参数下三条**全部**插了预取
（`grep -c` 得 3），包括那条只有一个样本的。也就是说 OFF 那组期望是真的，
而 `=2`/`=5` 两组在旧二进制上因为旋钮不存在直接报错——测试在不打补丁时 FAIL。

**A/B 通路。** `config/aarch64-llvm20-upf.cfg` 新增 `%{mincount}`（默认 0），
按 `%{minexposed}` 的样子接到 9 条 upf 链接行上，用 §14.12 那节新加的
`pair_knob.sh` 分级测（两侧都开 upf，各有自己的 label 因此各只构建一次）：

```
bash upf_tools/scripts/pair_knob.sh 502.gcc_r 5 mc0 "" mc5 "--define mincount=5"
```

502.gcc_r 先测：23.2% 的插入点在 `count<5` 这一档，是全套里比例最高的。

⚠️ **还没有任何性能数字。** 机器在跑 §14.6.2 的 520 测量（对照组第 4 轮），
构建排在 `upf_tools/after_run_build_and_test.sh` 里等它结束。

### 14.15 间接调用这个盲点：不是没做，是当前 profile 里没有可依据的数据（2026-09-13，已核实）

Layer 2 / Layer 3 在 `!CB->getCalledFunction()` 上直接退出，
所以经函数指针和虚函数的调用一律不进候选。520.omnetpp_r 是 C++ 消息派发，
523.xalancbmk_r 是虚函数密集，这个盲点一直被记为"待补"。

原本设想的补法是：用 profile 里的间接调用目标（AutoFDO 的 call target 记录）
定出主导目标，再按 Layer 2 那套把它的地址切片克隆到调用点前。
**这条路在当前 profile 上不存在**——本机的 profile 是 SPE 数据源采样经
llvm-profgen 写出的，`llvm-profdata show --sample` 每个函数都是
`No inlined callsites in this function`：只有 body samples 和 load profile entries，
一条 call target 记录都没有（call target 要靠分支/LBR 数据，SPE 那一路不产）。

所以这不是"没顺手做"，是**没有输入**。要做就得先换一套采样（加 LBR 或
`perf record -b`）重采全套 profile，那是独立的一步。

顺带记一条安全性上的结论，免得以后凭直觉去做：即使拿到了主导目标，
把该 callee 的切片克隆到间接调用点前也**不是无条件安全**的。
预取本身不会出错（地址错只是白取一次），但切片里若含**访存**，
非故障性（`Safe`）的论证是建立在"实参指向该 callee 期望的那种对象"之上的，
实际目标换成另一个类之后这个论证不成立。真要做，得额外限制成
**切片里没有任何 load**（纯实参算术）的那一类。

---

## 15. 本轮落地：六个提交 + 在跑的测量队列（2026-09-13）

### 15.1 六个提交

分支 `feature/universal-prefetcher-dev20`，接在 `386e4fe18f05` 之上。全部
94/94 lit 通过；每个带新启发式的提交都自带一个在**不打补丁时会 FAIL** 的
lit 测试（验证方式见 §11.8 纪律）。

| commit | 内容 | 旗标 | 默认 |
|---|---|---|---|
| `558e5c199e2e` | 把**被拒**的候选也打出来，并在放置行上补 `loop=` | — | 随 `-prefetch-verbose-dump` |
| `782ed2159163` | Direction A 的提前量按"确定会执行到"来数（§14.9） | `-prefetch-call-chain-honest-lead` | `false` |
| `540652847fa1` | 没有 trip count 兜底时 ring buffer 向下取整（§14.6.1） | `-prefetch-ring-round-up-needs-trip-count` | `false` |
| `cede95efa7bd` | 拒绝键在 line 0 上的 profile 条目（§14.12） | `-prefetch-allow-line-zero-profile` | `false`（**即修复默认生效**） |
| `07ce60988853` | 最小样本数闸门（§14.14） | `-prefetch-min-profile-count` | `0`（**即保持现状**） |
| `51fc4e798457` | dedup 把两条条目并成一条时，报出两边的 count / avg / 放大倍数（§14.13） | — | 随 `-prefetch-verbose-dump` |

只有 `cede95efa7bd` 改了默认行为，其余四个都是"先给旋钮，后拿数据"。这样每个
A/B 都是**一个变量**，而且反过来关掉就能复现旧行为。

`782ed2159163` 和 `51fc4e798457` 本身不改生成的代码，是为了让接下来两件事可测：
前者要先看 `lead=` 的分布才能定阈值，后者要先看 `slower=` / `scale=` 才能判断
"按份数放大"在真实插入点上放大了多少。

链接路径已验证：`clang -flto=thin -fuse-ld=lld` 带上三个新旗标退出 0、无输出，
即 `build_relase/bin/lld` 里确实有这四个旋钮（这正是 §11.10 那次翻车的检查项）。

### 15.2 在跑的队列

`upf_tools/run_queue_mincount.sh`，07:22 启动，日志
`upf_tools/results/queue_mincount.log`：

1. **502.gcc_r 同二进制对照，ABBA，n=8。** 本项目量过的底噪全在 520 上
   （§11.9：配对区间半宽 1.99%）。520 是单次长 invocation 且全套里最受 DRAM 限制，
   gcc 是五次短 invocation 求和（§ 见 memory `project_prefetch_per_invocation`），
   没有理由认为两者的离散度一样。**在这一段说出它的半宽之前，下面两段都不是结论。**
2. **502.gcc_r：`mincount=0` vs `mincount=5`，n=10。** 全套里样本数不足 5 的
   放置点最多的一档（499 个放置里 116 个），而且单次约 230 s，所以 n 给最大。
3. **500.perlbench_r：line 0 放行 vs 拒绝，n=8。** 方向反过来——修复已经是默认，
   所以 A 侧要显式 `--define linezero=true` 去要回旧行为。perlbench 172 个放置里
   有 10 个是它拿掉的。

读法：`python3 upf_tools/scripts/paired.py upf_tools/results/queue_mincount.log`。
`paired.py` 会把任何一侧没出数的轮次显式丢弃并报出来（§11.10）。

**队列跑着的时候不要动 config，也不要在别的核上编译**——这两条正是 §11.10
那次把一整组测量作废的原因。因此"`lead=` 分布"那一步（要一次 verbose 构建）
排在队列之后。

### 15.3 队列结果：502 的底噪是 520 的一半，两个旋钮都是零（2026-09-13）

`upf_tools/results/queue_mincount.log`，07:22–11:57 跑完。

| 段 | n | 配对Δ | 95%CI | 半宽 | 完全打平 | 符号检验 | 判定 |
|---|---|---|---|---|---|---|---|
| 502 同二进制对照 | 8 | +0.06% | [−0.97%, +1.08%] | **1.02%** | 5/8 | 1/3, p=1.00 | 底噪 |
| 502 `mincount=5` vs `0` | 10 | −0.53% | [−1.30%, +0.24%] | 0.77% | 5/10 | 2/5, p=1.00 | **无效应** |
| 500 line 0 拒绝 vs 放行 | 8 | −0.14% | [−1.00%, +0.72%] | 0.86% | 0/8 | 4/8, p=1.00 | **无效应** |

三条结论：

1. **502 的底噪半宽 1.02%（n=8），是 520 的 1.99%（n=5）的一半。** 换子项比加样本
   划算得多，而且 502 单次 225 s 对 520 的 490 s。以后 ~1% 这一档的旋钮 A/B 都在 502 上跑。
2. **`-prefetch-min-profile-count=5` 在 502 上没有效应。** 它拿掉 494 个放置里的 114 个
   （§14.14 / `dumpstat.py`），点估计还是 −0.53%（即 mincount=5 稍慢），CI 跨 0，
   符号检验 2/5。**"样本数不足的条目描述不了一条 load"这个论证是对的，但按它去掉
   114 个放置换不来时间。** 旋钮留着、默认 0，不要再花机器时间往上加样本。
3. **拒绝 line 0 的条目也没有效应**（500 上 −0.14%）。它拿掉 171 个放置里的 10 个。
   这条改动的理由是**它键错了**（§14.12），不是它快；默认开着不需要性能理由，
   但也不能记成一项收益。

#### 底噪的形状不是正态，`paired.py` 因此加了符号检验

看对照段的原始值：`224 225 225 225 225 223 225 221`——**众数 225，偶尔更快，从不更慢**。
每轮差值有 5/8 精确为 0，t 区间的宽度完全由两三个单侧离群值撑起来，
均值是这个形状的错误统计量。所以 `paired.py` 现在同时报**差值中位数**和
**对"有差异的轮次"做的精确符号检验**（无分布假设）。

校准一下它的灵敏度：全部同向时 n=4 是 p=0.125，n=5 是 p=0.0625，**n≥6（p=0.031）
才可能 <0.05**。所以 §14.1 那个 520 `layer3=false` 的 −1.06%（**4/4** 同向，
t-CI 不含 0）在符号检验下是 p=0.125——不构成结论。
这跟 §11.9 的判断一致：那一档效应在 n=5 上量不出来。

### 15.4 诚实提前量：Direction A 今天有 78–89% 的插入靠的是不存在的提前量（2026-09-14）

`upf_tools/scripts/dump.sh` 把每个子项归档的链接命令用当前 `build_relase` 重放一遍
（只写 /tmp，不碰 SPEC 树），加上 `-prefetch-call-chain-honest-lead=true`：

| 子项 | chain 插入 off | on | 变化 | 存活者 lead 中位 | 最小 |
|---|---|---|---|---|---|
| 500.perlbench_r | 130 | **14** | −89% | 33 | 11 |
| 502.gcc_r | 451 | **98** | −78% | 40 | 18 |
| 520.omnetpp_r | 36 | **4** | −89% | 53 | 14 |
| 523.xalancbmk_r | 123 | **75** | −39% | 44 | 15 |

**这不是一个小修正。** Direction A 的唯一闸门是"调用点到 load 之间的指令数 ≥ 平均延迟"，
而这个数的两项都不是提前量（§14.9）：预取就插在 call 之前，所以调用点**之前**的指令
早就执行完了，一条提前量都不买；callee 那一项取的是它的整个静态大小，不是必然会执行到
load 的那部分。按"必然执行到"重新数，四个子项里有三个掉了九成左右。

523 只掉 39% 是个信号：它恰好是**已知退化由 Direction A 造成**的那个子项
（§13.2：关掉 Layer 3 把 −1.24% 变成 +0.09%）。如果诚实提前量是对的规则，
它在 523 上应该复现关掉 Layer 3 的效果；如果只掉 39% 就够，说明剩下那 75 条不是问题。
这条 A/B 正在跑（`upf_tools/run_queue_lead.sh`，523 → 502 → 500 → 520）。

#### 顺带从同一批 dump 里读出来的三件事

1. **pass 已经极度保守：候选里 98.9% 被拒。** 502 是 7998 个候选 → 84 个放置，
   500 是 1197 → 13。所以"少插一点"这个方向的空间远比想象的小——真正的问题是
   剩下那 1% 是不是选对了。
2. **Layer 2（callee）在 502/500/520 上一条都没插。** 502 的 2477 个 callee 候选
   100% 被拒。这一层今天是死代码。
3. **cache line 去重的放大基本是良性的**（§14.13 的悬案）：502 有 5651 次合并，
   `slower=` 中位 297、`scale=` 中位 1.97；真正病态的（`slower<5` 且放大 >4 倍）
   只有 21 次，占 0.4%。**这个缺口不值得再修。**

#### `loop=` 在 release 构建里是空的（已修，`ecd192859f50`）

重放 520 的 dump 时发现 `loop=` 后面什么都没有：它打的是 header 基本块的名字，
而 release 构建丢弃 value name——**恰恰是这条线加进来要解决的那种构建**
（findGateDesc 三个循环被读成一条 load 插了三次，就是在 LTO dump 里）。
改成名字没了就打循环自己的起始行号 + 嵌套深度。测试
`placement-loop-identity.ll` 用 `-discard-value-names` 复现 release 的行为
（它拒绝文本 IR，所以先 `llvm-as`），已验证不打补丁时 FAIL。

## 16. 诚实提前量 A/B：四个子项跑完（2026-09-14）

`-prefetch-call-chain-honest-lead` 把 Direction A 的提前量从"调用点之前的指令数
+ callee 静态大小"改成"确定会在预取和 load 之间执行的指令数"。§15.4 的 census 说
它会删掉 39%–89% 的 chain 放置。这一节是它对时钟做了什么。

命令：`nohup bash upf_tools/run_queue_lead.sh > upf_tools/results/queue_lead.log 2>&1 &`
起 2026-09-14 03:18，止 09:45，绑核 383，ABBA，弃预热。
分析：`python3 upf_tools/scripts/paired.py upf_tools/results/queue_lead.log`。

### 16.1 四组原始轮次

523.xalancbmk_r，n=8（正 = hloff 更慢，即诚实提前量更快）：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| hloff | 210 | 212 | 211 | 211 | 210 | 212 | 206 | 210 |
| hlon | 206 | 202 | 208 | 211 | 208 | 208 | 203 | 212 |

502.gcc_r，n=10：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 |
|---|---|---|---|---|---|---|---|---|---|---|
| hloff | 214 | 216 | 222 | 215 | 225 | 219 | 218 | 220 | 220 | 224 |
| hlon | 217 | 219 | 223 | 216 | 216 | 223 | 221 | 218 | 226 | 224 |

500.perlbench_r，n=8：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| hloff | 363 | 364 | 367 | 369 | 368 | 369 | 369 | 369 |
| hlon | 370 | 370 | 371 | 370 | 370 | 364 | 364 | 371 |

520.omnetpp_r，n=6：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---|---|---|---|---|---|
| hloff | 496 | 479 | 503 | 500 | 488 | 499 |
| hlon | 468 | 502 | 502 | 502 | 502 | 478 |

### 16.2 汇总

| 子项 | chain 放置 关→开 | 配对差 | 95%CI | 半宽 | 符号检验 |
|---|---|---|---|---|---|
| 523.xalancbmk_r | 123 → 75（−39%） | **+1.43%** | [+0.03%, +2.82%] | 1.39% | 6/7，p=0.125 |
| 502.gcc_r | 451 → 98（−78%） | −0.46% | [−1.81%, +0.90%] | 1.36% | 2/9，p=0.180 |
| 500.perlbench_r | 130 → 14（−89%） | −0.41% | [−1.43%, +0.61%] | 1.02% | 2/8，p=0.289 |
| 520.omnetpp_r | 36 → 4（−89%） | +0.37% | [−3.78%, +4.52%] | 4.15% | 3/6，p=1.000 |

**四组没有一组达到 p<0.05。下面的话都不是结论，是读数。**

### 16.3 真正的发现：被删掉的那些预取本来就没在赚钱

不要只看"全都不显著"就翻篇。把删除量和代价放在一起看：

- 502 删掉 **353 条** chain 预取（451→98），时钟变化 −0.46%，半宽 1.36%；
- 500 删掉 **116 条**（130→14），变化 −0.41%，半宽 1.02%。

这两个恰恰是 Layer 3 最活跃的子项。删掉其中 78% 和 89%，**测不出代价**。
那 469 条预取是净开销——发射的指令、占用的 MSHR、挤掉的 cache 行——
换来的是不存在的提前量。诚实提前量不是"牺牲覆盖率换正确性"，
它删的是从来没有产出的东西。

**这句话的边界要说清楚**：502 的 CI 上界允许真实损失达到 1.81%，500 允许 1.43%。
所以正确的表述是"在 95% 置信下损失不超过 1.8%/1.4%，且未被检出"，
而不是"证明了零代价"。

### 16.4 523：方向对，轮次不够

523 是**已知退化由 Direction A 造成**的子项（§13.2：关掉 Layer 3 把 −1.24% 变成
+0.09%）。诚实提前量在它上面拿回 **+1.43%**，落点和整层关掉几乎相同——
但保留了 123 条里的 75 条，而不是 0 条。两条互相独立的路径给出同一个落点，
这比任一条单独的证据强。

但 8 轮里 1 轮完全打平，剩下 7 轮 6 胜 1 负，p=0.125——**这是 n=7 能达到的上限**。
要 p<0.05 至少需要 7/7（p=0.016）或 10/12（p=0.039）。**523 必须补轮次**，
这是这一节留下的唯一一个明确的待办。

### 16.5 520 这组作废

半宽 4.15%，单轮摆动 ±5%，远差于 §15.3 记录的 1.99%。
注意 hlon 那一侧 502 出现了 4 次——又是众数复现 + 单侧离群的形状（§15.3）。
n=6 在 490 秒一轮的子项上不够。**这组数据不支持任何读数**，
520 的诚实提前量效果仍然未知。

### 16.6 对默认值的影响

`-prefetch-call-chain-honest-lead` 暂不翻默认值。理由不是"没有收益"——
证据方向是好的（1 个子项正收益 +1.43%，2 个子项删掉大部分放置无可测代价）——
而是**没有一组过 p<0.05**，翻默认值需要 523 那组补到显著为止。
design doc §5.2 该条已从"尚未测量"改为"已测，方向有利但未达显著"。

---

## 17. 523 为什么在翻完两个默认之后仍然 −1.37%（2026-09-16）

> **2026-09-17 更正（只更正结论数，不更正归因）**：本节的 −1.37% 属于 2026-09-16
> 那个构建。字节距离闸门（`512ff23ff65e`，默认翻成 true 于 `4672c1a03d62`）落地之后
> 重测，**523 upf vs base 是 +2.66%**（n=10、95%CI [+2.01%, +3.31%]、10/10 轮同向），
> 见 §19.12。本节下面的归因——523 不是内存受限子项、预取器多发 +1.114% 指令去抢一个
> 0.5% 的池子——不但仍然成立，而且正是那次反超的原因：闸门删掉的就是这笔开销。
> 唯一失效的是"523 相对 base 慢 1.37%"这句话的现在时。
> 另注：本节的 −1.37% 是在 `-prefetch-profile-trip-count` 被配置钉死成 false 时测的
> （§17.1b），与 §19.12 差的不止闸门一项，**两个数不可相减**（§19.12a）。

问的是交接文档 §7.3 那一条：两个默认都翻成 true 之后，523.xalancbmk_r 相对 base
仍然稳定慢 1.0%–1.4%，CI 不含 0，是全套里唯一一个效应稳定的退化。**退化从哪来。**

结论先给：

> **523 根本不是内存受限的子项。它全程只有 0.55% 的周期花在 `stall_backend_mem`
> 上，只有 0.027% 的访存到得了 DRAM。预取器在这个子项上多发了 +1.114% 的指令，
> 去抢一个最多值 0.5% 的池子。−1.37% 就是这笔账。**
>
> **它之所以会去插，是因为 `isDelinquentLoad` 的"快基线"是写死的
> `L1LatencyCycles = 4.0f`，而本机 profile 里一条纯 L1 命中的 load 平均要 9.5 个周期。
> 成本模型把这 5~8 个周期的差额全部反解到 ≤2% 的慢份额上，于是一条 avg=10、
> 97% 命中 L1 的 load 被判成 `slowlat=1334`。`-prefetch-min-latency=15` 和
> `-prefetch-min-exposed-stall=4` 两道闸门因此同时失效。**

这一节同时补上交接文档 §4 要求的三个提交的测量记录（§17.2），以及本轮发现的
两个测量基础设施失效（§17.1）——后者决定了前面若干节的口径要重新读。

### 17.1 先说基础设施：两处失效，其中一处影响已有结论

**（a）`upf_ab.sh` 两侧共用一个二进制。** 交接文档 §5 把原因记在配置上（"在用的
配置没有 `%{tag}`"）。**核对下来不是**：`/home/lzy/speccpu2017/config/aarch64-llvm20-upf.cfg`
第 25–27 行有 `%ifdef %{tag} / %define label upf_%{tag}`。失效的是 `upf_ab.sh`——
它从来不传 `--define tag`。于是两侧都带 `--define upf` 时两侧 label 都是 `upf_opt`，
第二次 `build` 覆盖第一次，而 `one()` 不重建，两侧跑的都是 B 的二进制。

已修：`upf-measurement/upf_ab.sh` 现在给 A 侧 `--define tag=a`、B 侧 `--define tag=b`，
并在预热之前加了 `check_two_binaries()`——两个 exe 必须都存在、且 md5 不同，否则退出。
（`ignore_errors = 1` 让链接失败也 exit 0，所以退出码证明不了任何事，必须看产物。）
修好的脚本已装到 `/home/lzy/speccpu2017/upf_ab.sh`，旧的存为 `.pre-2026-09-16`。

受影响的结论：`hl_margin.log`（+4.29%）、`hl_margin2.log`（−2.03%）、
`hl_margin3.log`（+0.70%）三组全部作废，它们是同二进制对照。顺带它们给出一个数：
**523 上带离群值的同二进制底噪，n=10 半宽可以到 8%**，比 memory 里记的"绑核 2.8%"差得多。

**（b）SPEC 配置把 `-prefetch-profile-trip-count` 钉死在 false。** 配置第 44 行是
`%ifndef %{tripcount} / %define tripcount false`，而九条 upf 链接行**无条件**发射
`-Wl,-mllvm,-prefetch-profile-trip-count=%{tripcount}`。`a956a5b4c78a` 在编译器里把
这个默认翻成了 true，配置里没跟着翻。

**后果：到本轮为止每一组"当前默认值"的 SPEC 数据，实际测的都是 trip-count 关闭。**
包括 §17.2 那张表里的 `rebase_new.log`（n=10，−1.37%）。`honestlead` 不受影响——
它在配置里是 `%ifdef` 有值才发射，没给就落到编译器默认（true），这是对的写法。

已修：两份配置的默认都改成 true（在用的那份备份为 `.pre-tripcount-2026-09-16`）。
**注意这改变了"不加 define"的含义**，所以本节之后的数据和本节之前的不可直接并列。

### 17.2 三个提交的 A/B 原始轮次（交接文档 §4 要求的表）

符号同 `upf_ab.sh`：**正 = B 更快**，B 一律是开了新行为的那侧。
全部绑核 383、弃预热、ABBA。**以下每一组的 upf 侧都因为 §17.1(b) 而实际关闭了
trip-count**，`trip523`/`trip502` 两组除外（它们显式 `--define tripcount=true`）。

`rebase_new.log` — 523，base vs upf（当时以为是"当前默认"），n=10：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 |
|---|---|---|---|---|---|---|---|---|---|---|
| base | 206 | 212 | 212 | 209 | 210 | 211 | 211 | 213 | 211 | 210 |
| upf | 215 | 216 | 212 | 209 | 214 | 213 | 211 | 216 | 216 | 212 |

配对 **−1.37%**，95%CI [−2.33%, −0.42%]，7/10 轮 upf 更慢，**CI 不含 0**。

同一队列的 502 跑到第 8 轮被重装打断（base 229/227/229/230/229/229/229/229，
upf 230/228/230/230/230/229/229/229）：逐轮差 ≤1 秒，形状是持平，没有 CI。

`hl523.log` — 523，base vs upf(honestlead=true)，n=10：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 |
|---|---|---|---|---|---|---|---|---|---|---|
| base | 212 | 213 | 211 | 212 | 209 | 212 | 210 | 211 | 211 | 209 |
| upf | 212 | 212 | 215 | 211 | 214 | 215 | 213 | 213 | 216 | 211 |

配对 **−1.04%**，95%CI [−1.81%, −0.28%]，7/10 轮更慢，**CI 不含 0**。

| 日志 | 子项 | 对比 | n | 配对Δ | 95%CI | 判定 |
|---|---|---|---|---|---|---|
| `trip523.log` | 523 | base vs upf(trip) | 5 | −0.66% | [−1.56%, +0.23%] | 跨 0 |
| `trip502.log` | 502 | base vs upf(trip) | 5 | −0.09% | [−0.33%, +0.16%] | 跨 0 |
| `trip520_fixed.log` | 520 | base vs upf(trip) | 5 | +7.95% | [−17.54%, +33.45%] | **作废**（round 1 base=737 离群） |
| `both520.log` | 520 | base vs upf(两默认) | 5 | −0.55% | [−1.56%, +0.45%] | 跨 0 |
| `cs523.log` | 523 | base vs upf | 5 | −1.35% | [−2.77%, +0.08%] | 跨 0 |

**怎么读**：§16.4 记的 "+1.43%" 是 upf(关) vs upf(开) 的相对比较，口径不同。
翻完两个默认之后 523 相对 **base** 仍然是 −1.0%~−1.4%。两者不矛盾：诚实提前量
比它自己的旧行为好，但没有把 523 拉回正数。**引用 §16 的结论时必须带上这一句。**

### 17.3 523 的内存行为：用 PMU 直接量

不再靠 profile 推断，直接对两侧的可执行文件各跑两遍 `perf stat`。
`523.xalancbmk_r` 的 ref 是 5 次 invocation，这里只跑最重的 `t5.xml`（≈200 s），
二进制从 SPEC 树拷到 `/tmp/upfperf/{base,cur}/`，输入文件符号链接过去，绑核 383：

```
perf stat -e cycles:u,instructions:u,stall_backend:u,stall_backend_mem:u,\
l1d_cache_refill:u,ll_cache_miss_rd:u -x, -o $d.$i.stat \
  -- taskset -c 383 ./xalan -v t5.xml xalanc.xsl
```
顺序 base1 → cur1 → cur2 → base2（ABBA），`perf_event_paranoid=2` 所以全部 `:u`。
原始计数（`/tmp/upfperf/*.stat`，两侧输出 62663220 字节逐字节相同）：

| 计数器 | base run1 | base run2 | cur run1 | cur run2 |
|---|---|---|---|---|
| cycles:u | 475,110,057,318 | 475,408,068,258 | 486,456,639,534 | 493,285,885,541 |
| instructions:u | 1,106,062,642,554 | 1,106,062,642,226 | 1,118,387,955,844 | 1,118,387,955,798 |
| IPC | 2.33 | 2.33 | 2.30 | 2.27 |
| stall_backend:u | 7,384,173,400 | 6,896,164,016 | 7,519,352,772 | 7,857,780,730 |
| stall_backend_mem:u | 2,643,664,552 | 2,282,315,768 | 2,371,694,482 | 2,299,339,494 |
| l1d_cache_refill:u | 49,721,861,298 | 49,782,764,421 | 49,864,247,834 | 49,861,604,372 |
| ll_cache_miss_rd:u | 91,579,254 | 100,204,231 | 82,311,206 | 85,090,416 |

补一轮 base 侧的缓存全景（`base.cache.stat`）：

| l1d_cache | l1d_cache_refill | ll_cache | ll_cache_rd | ll_cache_miss_rd | mem_access |
|---|---|---|---|---|---|
| 442,791,349,785 | 49,804,781,959 | 39,536,753,760 | 1,803,258,856 | 101,066,240 | 378,447,655,482 |

三个数把问题定死：

1. **能回收的池子只有 0.55%。** `stall_backend_mem` 2.28–2.64e9，对 475e9 周期是
   **0.48%–0.56%**。预取器再完美也只能拿这一点。
2. **几乎没有访存到得了 DRAM。** `ll_cache_miss_rd` 101M 对 `mem_access` 378e9 是
   **0.027%**；LLC 读 1.80e9 里只有 5.6% miss。523 的工作集基本装得下。
3. **指令数是确定的，两次只差 328 条。** base 1.10606e12 → cur 1.11839e12，
   **+12,325,313,290 条 = +1.114%**。IPC 2.33 → 2.30/2.27。
   IPC 不变时 +1.114% 指令就是 +1.114% 时间——**和 SPEC 量到的 −1.0%~−1.4% 对得上。**

预取确实在干活：`ll_cache_miss_rd` 从 91.6M/100.2M 降到 82.3M/85.1M，**少 12%–15%**
（≈15M 次 LLC 读 miss）。但 15M 次 miss 就算每次省 200 周期也只有 3e9 周期 = 0.6%，
而且这 15M 只是"没进 LLC miss"，不等于省下了 DRAM 往返。
**拿 0.3% 量级的收益去换 1.1% 的指令开销，是 4:1 的亏本买卖。**

静态计数：`llvm-objdump -d | grep --text -cE 'prfm|prfum'` 在 base 侧 0 条，cur 侧 **115 条**
（58 个放置点，见 §17.4）。

### 17.4 为什么 pass 会往这里插：58 处放置的普查

用 `upf_tools/scripts/dump.sh 523.xalancbmk_r upf_opt` 拿当前 HEAD 重放归档的链接命令
（`/tmp/upfdump/523.xalancbmk_r.upf_cur/dump.txt`），58 条 `[Prefetch] placed`：

| 指标 | 值 |
|---|---|
| 放置层 | chain 49 条，loop 9 条，**cross-function 0 条** |
| **dram 份额** | **全部 58 条都是 0.000**；remote 也全是 0.000 |
| L1 命中份额 | 中位数 **0.942**，最大 1.000 |
| L3 份额 | 中位数 0.004，最大 0.333 |
| avg latency | 中位数 **14.5** 周期，最小 9，最大 84 |
| avg ≤ 15（低于 `-prefetch-min-latency`）的放置 | **29/58** |
| dump 里的 exposed | 中位数 7.85，**最小 5.0**（闸门是 4） |
| `slowlat` 落在 `MaxLatency` 钳位上 | 42/58 |
| `exposed == avg − 4`（完全未钳位） | 21/58 |

**没有一条放置是冲着 DRAM 去的。** 中位数那条是"94% 命中 L1、平均 14.5 周期"的 load。
profile 侧同样的结论：523 的 1144 条 load entry 里 **442 条（38.6%）过闸门**。

### 17.5 根因：`L1LatencyCycles = 4.0f`

`UniversalDataPrefetch.cpp:556`：

```cpp
static constexpr float L1LatencyCycles = 4.0f;   // 写死，不来自 TTI，不是 cl::opt
```
它同时是 `-prefetch-min-exposed-stall` 的默认值（:563），也是 `slowLatencyWithL2()`
(:776) 反解慢延迟时用的"快基线"：

```cpp
float Slow = (Mean - (1.0f - Share) * FastBaseline) / Share;
return std::clamp(Slow, Mean, std::max((float)P.MaxLatency, Mean));
```

**本机上一条纯 L1 命中的 load 平均不是 4 个周期。** 直接从 profile 里取只有 L1 来源、
其它四级全为 0 的 entry：

| profile | 纯 L1 entry 数 | 平均延迟（按 count 加权） | 不加权均值 | 中位数 |
|---|---|---|---|---|
| 523.xalancbmk_r | 588 / 1144 | **9.50** | 12.94 | 10.0 |
| 500.perlbench_r | 3011 | 10.05 | | |
| 502.gcc_r | 17882 | 12.00 | | |
| 505.mcf_r | 25 | 8.38 | | |
| 520.omnetpp_r | 169 | 10.82 | | |
| 525.x264_r | 821 | 10.07 | | |
| 531.deepsjeng_r | 390 | 9.37 | | |
| 541.leela_r | 177 | 9.02 | | |
| 557.xz_r | 121 | 9.90 | | |

**九个 profile 全部落在 8.4–12.0，没有一个接近 4。** 顺带：**九个 profile 的
dram+remote 计数全部恰好为 0**——这台机器的 SPE 采样里没有任何一条 load 归到 DRAM。
交接文档 §7.3 写的"523 是全套里最 DRAM 受限的子项（4.95% L3+RAM）"里的
4.95% 全部是 L3 那一列，RAM 是 0。

于是发生这件事：平均延迟里那 5–8 个周期的"正常 L1 开销"被当成慢访问的证据，
除以一个 1%–2% 的慢份额，放大 50–100 倍。两个最热的放置点：

```
XMLString.hpp:1697  count=669412 avg=12 max=1578  L1:0.925/L2:0.059/L3:0.016/dram:0.000  slowlat=501.8  exposed=8.0
XMLString.hpp:1768  count=234558 avg=10 max=1334  L1:0.969/L2:0.027/L3:0.004/dram:0.000  slowlat=1334.0 exposed=5.4
```
一条平均 10 个周期、97% 命中 L1 的 load，被这个模型判成 **1334 周期**。

两道闸门因此同时退化成恒真：
- 未钳位时 `exposed ≡ Share·(Slow−4) ≡ Mean − 4`（在 21/58 条上逐条验证成立），
  所以 `-prefetch-min-exposed-stall=4` 等价于 "**avg ≥ 8**"；
- `slowlat ≥ 15` 在 Share≈1.5% 时等价于 "**avg ≥ ~4.2**"。

`-prefetch-min-latency=15` 和 `-prefetch-min-exposed-stall=4` 这两个旋钮，
在真实 profile 上**一个都没有在过滤**。这解释了 §15.3 "`-prefetch-min-profile-count`
实测无效应"那一类结论——闸门本来就不在起作用的位置上。

### 17.6 乘数：Layer 3 按调用点复制

58 个放置点不是 58 条不同的 load。按源位置去重：

| 源位置 | 放置次数 | count | avg | L1 |
|---|---|---|---|---|
| `./xercesc/util/XMLString.hpp:1768` | **22** | 234,558 | 10 | 0.969 |
| `XMLReader.cpp:575` | 5 | 2 | 27 | 0.000 |
| `./xercesc/util/XMLString.hpp:1697` | **3** | 669,412 | 12 | 0.925 |
| `./xercesc/util/BaseRefVectorOf.c:242` | 2 | 120 | 16 | 0.875 |
| `./xercesc/util/ValueVectorOf.c:217` | 2 | 83 | 41 | 0.000 |
| `./xercesc/util/BaseRefVectorOf.c:250` | 2 | 2,106 | 31 | 0.880 |

Layer 3 把 callee 里的一条 load 复制到每一个调用点，**并且给每个副本记上聚合后的
同一个 count**。两条 `XMLString.hpp` 的 load 占 523 全部 load 采样的 **61%**
（669412+234558 对 1,480,357），被复制成 25 个放置点。
58 个放置点的 count 之和是 **7,440,592**，而整个 profile 只有 1,480,357 次采样——
**成本模型看到的热度是真实热度的 5 倍。**

§13.2 把 523 的退化归给 Layer 3 是对的（关掉 Layer 3：−1.24% → +0.09%），
但归因只到了"哪一层"。**真正的机制是"错误的快基线让两条 L1 命中的 load 通过闸门，
Layer 3 再把它们复制 25 份"**——两个缺陷叠乘，缺一个都到不了 −1.37%。

### 17.7 反事实：把快基线换成诚实值

拿 dump 里的份额逐条重算（先验证复刻：base=4.0 时 58 条的 `exposed` 与 dump 输出
逐条一致，0 条不符），换成本机实测的纯 L1 延迟：

| FastBaseline | 仍然通过闸门 | exposed 中位数 | 通过者占放置 count 权重 |
|---|---|---|---|
| 4.00（现状） | 58/58 | 7.83 | 100.0% |
| 9.50（523 纯 L1 加权均值） | **29/58** | 4.28 | **3.6%** |
| 12.94（不加权均值） | 28/58 | 1.56 | 3.6% |

按条数只砍掉一半，但**按热度砍掉 96.4%**——两条 `XMLString.hpp` 的 load 及其 25 个
副本全部被拒。剩下的 29 条是 `count` 只有个位数、L1 份额为 0 的冷 load，
它们插不插都不会有 1% 量级的指令开销。

profile 侧同向但更钝：523 的 1144 条里，base=4 过 442 条，base=9.5 过 394 条，
base=12.94 过 365 条。**条数上只降 17%**——因为 42/58 的 `slowlat` 压在
`MaxLatency` 钳位上，改基线动不了它们。所以：**改 `FastBaseline` 是必要的，
但不充分；`clamp` 到单个离群样本 `MaxLatency` 是第二个必须拆掉的东西**
（`universal-prefetcher-handoff.md` §2.3 列的三条造假，本节证实了其中两条在
523 上真实发生，且量级足以解释全部退化）。

### 17.8 这一节推翻了什么

1. **交接文档 §7.3 的前提错了。** "523 是全套里最 DRAM 受限的子项"——
   523 的 DRAM 份额是 **0**，九个 profile 的 DRAM 份额都是 0，
   `stall_backend_mem` 只占 0.55% 周期。523 不是该赚钱的地方，是最不该插的地方。
2. **交接文档 §5 的归因错了。** 同二进制不是因为配置缺 `%{tag}`（它有），
   是因为 `upf_ab.sh` 不传 tag。已修，见 §17.1(a)。
3. **本轮之前所有"当前默认值"的 SPEC 数据都不是当前默认值**，
   `-prefetch-profile-trip-count` 被配置钉死在 false。已修，见 §17.1(b)。
   `rebase_new.log` 的 −1.37% 要重新读作"trip-count 关闭时的 −1.37%"。
4. **§15.3「`-prefetch-min-profile-count` 无效应」需要重读。** 不是这个旋钮没用，
   是它下游的两道闸门（min-latency / min-exposed-stall）本来就不过滤任何东西。
5. **`hl_margin{,2,3}.log` 三组作废**（同二进制）。

**还没做的**：以上全部是离线普查和 PMU 计数，**没有任何一条改动进入 pass**。
改 `FastBaseline` 和拆 `MaxLatency` 钳位都是行为改动，按流程要先在
`docs/superpowers/specs/` 下写 spec，并且 lit 用例要先证明在不打补丁时 FAIL。
下一个该测的 A/B 也很清楚：**`-prefetch-min-exposed-stall` 从 4 调到 10**。
这个旋钮已经存在，不需要改代码，而且它能以另一条路径达到 §17.7 那个落点——
在 58 个放置点上逐条扫这个阈值：

| `-prefetch-min-exposed-stall` | 4 | 6 | 8 | **10** | 12 | 16 |
|---|---|---|---|---|---|---|
| 仍然放置 | 58 | 31 | 29 | **26** | 23 | 19 |
| 占放置 count 权重 | 100.0% | 30.6% | 30.6% | **3.6%** | 3.6% | 3.6% |

10 是台阶的落点（`XMLString.hpp:1697` 的 exposed=8.0 在此被拒），权重降到 3.6%，
与 §17.7 把 FastBaseline 换成 9.50 的结果完全一致。命令：

```bash
bash upf_ab.sh 523.xalancbmk_r 10 \
  "--define upf --define minexposed=10" "--define upf --define minexposed=4"
```
两侧都带 `--define upf`，所以**必须用修好的 `upf_ab.sh`**（§17.1a），
否则又是同二进制。假设是：如果 −1.37% 主要来自这 96.4% 的热度权重，这一组应该
量到 +1% 量级的正向差；如果量不到，说明退化另有来源，上面这套账就不成立。

### 17.9 上面这套账被自己的实验推翻了；真正的 +12.3e9 指令在别处（2026-09-16）

§17.6/§17.7/§17.8 把 523 的退化归给"Layer 3 把两条热的 `XMLString.hpp` load
按调用点复制了 25 份"，并预测 `-prefetch-min-exposed-stall=10` 能拿回 ~1%。
**两条都被测量推翻。** 下面是原始数据和替代结论。

#### (a) `-prefetch-min-exposed-stall` 4 vs 10 的 A/B（`upf_tools/results/minexp523.log`）

```bash
bash upf_ab.sh 523.xalancbmk_r 10 \
  "--define upf --define minexposed=4" "--define upf --define minexposed=10"
```

符号同 `upf_ab.sh`：**正 = B 更快**，这里 B = minexposed=10。

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 预热(丢) |
|---|---|---|---|---|---|---|---|---|---|---|---|
| A (=4) | 222 | 214 | 213 | 214 | 213 | 213 | 217 | 217 | 212 | 215 | 220 |
| B (=10) | 216 | 220 | 223 | 215 | 213 | 214 | 214 | 221 | 218 | 217 | 214 |

中位数 A=214 B=216.5，**配对 −0.98%，95%CI [−2.54%, +0.57%]，7/10 轮 B 更慢**。
CI 跨 0，所以严格说是"量不出差别"；但预测的 **+1%** 落在 CI 之外，
而且点估计的符号是反的。**预测失败。**

两侧确实是两个不同的二进制（修好的 `upf_ab.sh` 的 `check_two_binaries()` 通过），
旋钮也确实起了作用：

| | 放置点 | 链接后 `prfm` | 放置点的 profile count 权重 |
|---|---|---|---|
| A (minexposed=4) | 57 | 115 | 7,502,807 |
| B (minexposed=10) | 24 | 66 | 69,327 |

`XMLString.hpp:1697` 和 `:1768` 连同它们的全部 25 份副本在 B 里都不见了。

#### (b) 决定性的一条：砍掉 99% 的热度权重，指令数只掉 0.0021%

对同一组二进制跑 `perf stat -e instructions:u`（`taskset -c 383`，各 2 次）：

| 构建 | 放置点 | instructions:u | 相对 base |
|---|---|---|---|
| base（无 upf） | 0 | 1,106,062,642,554 | — |
| upf_a（minexposed=4） | 57 | 1,118,387,955,825 / ...817 | **+12,325,313,271** |
| upf_b（minexposed=10） | 24 | 1,118,364,004,045 / ...024 | +12,301,361,491 |
| upf_l3off（`-prefetch-enable-call-chain=false`） | 11 | 1,118,370,373,250 / ...245 | +12,307,730,696 |

A→B 删掉 33 个放置点、占放置总 count 权重的 **99.08%**，指令数只减少
**23,951,780 = 总开销的 0.19%、程序的 0.0021%**。
A→l3off 删掉全部 46 个 chain 放置点，指令数同样几乎不动。

**所以 profile 里"热"的那些放置点根本不是成本所在**，
§17.6「Layer 3 的按调用点复制是乘数」和 §17.8 最后那段的预测一起作废。
顺带也推翻了本轮中途提出的第二个假设——
"Layer 3 按 callee 的采样数计价、却按 caller 的频率付账"——
`layer3=false` 把 Layer 3 全部去掉之后开销一分未少。

#### (c) 开销在剩下的 11 个 loop 层放置点里，而且集中在一个函数

对 base 与 l3off 各跑一次 `perf record -e instructions:u -F 499`，按符号折算成绝对指令数
（份额 × 该构建的 instructions:u 总数）：

| 符号 | base | l3off | Δ |
|---|---|---|---|
| `xercesc::ValueStore::contains` | 17.03% → 188.36e9 | 17.58% → 196.61e9 | **+8.25e9** |
| 其余全部符号 | — | — | 各在 ±1.7e9 的抽样带内 |

±1.7e9 是这次采样的本底：**代码逐字节相同**的函数（例如
`NameDatatypeValidator::compare`，两个构建都是 0x60 字节）也能漂 ±2~4e9，
所以这张表里只有 `ValueStore::contains` 这一行既足够大、又有代码改动佐证。

佐证是精确的：该函数从 **0x3f8 = 1016 字节涨到 0x424 = 1060 字节**，
反汇编 diff 显示**内层循环每次迭代多了正好 8 条指令**，全部为了发出一条预取：

```
ldr    x9, [x26, #0x10]        ; 重新读出 vector 对象
add    x8, x27, #0x7           ; 下标 + 距离（7 个元素）
cmp    x27, x25                ; 按 trip count 钳位
csel   x8, x8, x24, le
add    x9, x9, #0x18
ldnf1d { z0.d }, p0/z, [x9]    ; SVE 非故障 load，重建间接基址
fmov   x9, d0                  ; 向量寄存器 → 通用寄存器
prfm   pldl1keep, [x9, x8, lsl #3]
```

`+8.25e9 / 8 ≈ 1.0e9` 次迭代，量级自洽。base 二进制里 `prfm`/`prfum` 计数为 **0**，
l3off 为 **56**（11 个放置点经展开/克隆后的份数）。

#### (d) 这些预取取的是它正踩着的那条 cache line

上面那条 `prfm` 的元素宽度是 `lsl #3` = 8 字节，距离 7 个元素 = **56 字节**，
小于 64 字节的 cache line。**预取目标与当前迭代的访问在同一条线上的概率是 7/8。**

dump 里的放置行把参数写得很清楚：

```
placed in ValueStore::contains for ./xercesc/util/BaseRefVectorOf.c:250 layer=loop
  count=64769 avg=54 max=977 src=L1:0.642/L2:0.160/L3:0.198/dram:0.000/remote:0.000
  slowlat=256.0 exposed=50.0  dist=0 datadist=7 iter=74 trip=16 loop=hdr@200:d2
```

11 个 loop 层放置点**全部**是 `DirectionBIndirect`（都带 `datadist=`、都是 `dist=0`），
`datadist` 的分布是 `1×3, 2×2, 5×2, 7×1, 16×2, 31×1`。
从二进制里读回的距离同样落在一条线以内：
`prfm [x9, x8, lsl #3]` 配 `add x8, iv, #1/#2/#7`（8/16/56 字节）、
`prfum [x8, #0xc]` 配 `add x8, x8, #0x10`（16 字节）。

#### (e) 为什么闸门没拦住

pass 里有这道闸门，而且**本机的参数是对的**：

```cpp
bool UniversalDataPrefetch::strideCoveredByHardware(int64_t StrideBytes) const {
  unsigned Min = TTI->getMinPrefetchStride(0, 0, 0, false);
  unsigned LineSize = TTI->getCacheLineSize();
  if (LineSize > 0 && LineSize < Min) Min = LineSize;
  ...
```

`-mcpu=native` 在本机解析成 **`hip12`**（`/proc/cpuinfo` implementer 0x48 / part 0xd06，
`llvm/lib/TargetParser/Host.cpp:301`），而 `AArch64Subtarget.cpp:337` 给 HIP12 设的是
`CacheLineSize = 64`、`MinPrefetchStride = 1024`，所以阈值取到 64 字节，
步长 8 字节本该被拒。

**它没被调用。** `strideCoveredByHardware` 只有两个调用点
（`UniversalDataPrefetch.cpp:2247` 的 promote 路径、`:5202` 的 AddRec 直接路径），
而 `tryIndirectPlacement()`（`:5005`）整条路径**不做任何 cache line 判断**——
距离 `n` 全程以"迭代数"计（`latencyInIterations` → `PrefetchMaxIterationsAhead` 钳位
→ `fitDistanceToTripCount` → ring 的 2 的幂圆整），**从来没有换算回字节去和一条线比较**。
`BaseRefVectorOf.c:250` 这种"基址是循环内一条 load、下标是归纳变量"的地址
在 SCEV 里形不成 AddRec，于是走 indirect 路径，绕过了唯一那道闸门。

成本模型也拦不住：`isProfitable()` 里 indirect 那支的
`Overhead = ComputeCost * C.Profile.Count * IpcMultiplier`，`Benefit` 同样正比于
`Count`，**`Count` 两边约掉**（交接文档 §2.3 第 3 条），剩下的是一个纯粹逐迭代的比较：
8 条指令 对 `exposed=50.0`。模型无从知道这个循环是全程序第三热的函数的内层循环。
而那个 `exposed=50.0` 本身就是 §17.5 那个退化——`avg=54`、`FastBaseline=4`、
`50.0 = 54 − 4`；`slowlat=256.0` 也压在 `max=977` 的 `MaxLatency` 钳位上。

#### (f) 结论与仍然成立的部分

**仍然成立：**
- §17.3 的算术：预取器多发 **+1.114%** 指令，IPC 2.33→2.30/2.27，
  而 `stall_backend_mem` 只占 0.48–0.56% 周期、`ll_cache_miss_rd` 只占访存的 0.027%。
  在 IPC 恒定的假设下这就是全部的 −1.0~−1.4%。
- §17.5 的发现：`L1LatencyCycles = 4.0f` 对本机实测的纯 L1 延迟（523 上 9.50 周期）
  太低，`exposed` 退化成 `avg − 4`，两道闸门同时失效。

**被推翻：**
- §17.6 / §17.7 的归因（Layer 3 的按调用点复制是乘数）。
- §17.8 结尾的预测（`minexposed=10` 能拿回 ~1%）。
- 本轮中途的第二个假设（Layer 3 按 caller 频率付账）。

**新结论：523 的 +12.3e9 指令来自 11 个 `DirectionBIndirect` 的 loop 层放置点，
其中 ~2/3 来自 `ValueStore::contains` 一个函数；它们每次迭代付 8 条指令，
去预取一个平均落在自己已经踩着的那条 cache line 上的地址。
`tryIndirectPlacement()` 没有任何字节距离 / cache line 判断，
而 `isProfitable()` 约掉了 `Count`，因此既不知道距离太近、也不知道循环有多热。**

**下一步**（都还没做，且都是行为改动，按流程要先写 spec + lit，
并先证明不打补丁时 lit FAIL）：

1. 在 `tryIndirectPlacement()` 里补一道字节距离闸门：
   `n × 元素宽度` 必须至少一条 cache line，否则拒绝（或把 `n` 抬到一条线以上，
   但那会撞上 `fitDistanceToTripCount`——`trip=16` 的循环给不出这个距离，
   正确的答案多半是拒绝，或者走 `promoteToEnclosingLoop`）。
   这一条能直接解释并消除 523 上 9/11 的放置点。
2. `isProfitable()` 需要一个插入点频率的概念，不能让 `Count` 两边约掉。
3. `FastBaseline` 换成来自 TTI / profile 的值，并拆掉 `MaxLatency` 钳位（§17.5）。

先做第 1 条：它是唯一一条已经被反汇编逐条证实、且不需要新的延迟模型的。

---

## 18. 505.mcf_r 为什么只插 2 条：给 dump 补上拒绝原因之后的普查（2026-09-16）

### 18.1 问的是什么

523 的问题是**不该插的猛插**（§17.9）。交接文档 §7 第 5 条挂着一个相反的、
一直没解释的现象：505.mcf_r 是教科书式的 MLP 受限指针追逐负载，pass 却几乎不插。
这一节问的是：**505 的候选被哪一道闸门拒掉的。**

单一变量：无。这是一次普查，不是 A/B，不涉及运行时间。

### 18.2 先撞上的墙：这个问题在当时无法回答

每一处拒绝都 `++NumSkipped*`，而本机的构建是

```
CMAKE_BUILD_TYPE:STRING=Release
LLVM_ENABLE_ASSERTIONS:BOOL=OFF
LLVM_FORCE_ENABLE_STATS:BOOL=OFF
```

`NDEBUG` + `LLVM_FORCE_ENABLE_STATS=OFF` 使 `STATISTIC` 退化成一个 `operator++`
什么都不做、`-stats` 永远不打印的类，`LLVM_DEBUG` 一并消失。所以 **pass 把每一次
拒绝的理由记进了一块不存在的存储**，唯一活着的输出 `-prefetch-verbose-dump`
只在放置成功那条路上写。普查能算出"某个候选被报告过、从未被放置"（拒绝 =
candidate 行减 placed 行），但说不出被谁拒的。

就算重建打开 stats 也不对路：统计量是每次运行的总数，它说"41 个候选没过安全检查"，
不说"这一条 load 没过这一道检查"，而这里问的正是逐条。

排除过的怀疑对象：`-prefetch-top-n` 默认 `0`（= 全部），505 的链接命令也没设它，
所以不是排序截断。这一条用一次 grep 就排除了；剩下的每一个假设都需要一次实验，
因为没有任何一行可读。

于是先做诊断：spec `docs/superpowers/specs/2026-09-16-verbose-dump-rejections-design.md`，
plan `docs/superpowers/plans/2026-09-16-verbose-dump-rejections.md`。
`-prefetch-verbose-dump` 现在每个被拒的候选多打一行，带 `reason=<计数器>@<行号>`。
行号是有用的那一半——七个计数器覆盖五十来处拒绝点，`Safety` 从"被调函数是间接调用"
一直盖到"索引 load 没有夹紧"，而行号唯一指向一个 `if`。
新增 lit：`llvm/test/Transforms/UniversalDataPrefetch/rejection-reason.ll`，
已验证**不打补丁时 FAIL**（`PROFIT` / `BUDGET` 两个前缀报 "expected string not found"），
打补丁后整套 96/96。

### 18.3 命令与原始计数

```bash
pgrep -c specperl          # 0
cd build_relase && ninja opt clang lld llc llvm-create-load-profile
cd /home/lzy/speccpu2017 && unset ANTHROPIC_API_KEY
bash upf_tools/scripts/dump.sh 505.mcf_r upf_opt
# link 1 rc=0  2 placed   →  /tmp/upfdump/505.mcf_r.upf_opt/dump.txt (197 行)
```

归档链接行里的相关旗标只有 `-prefetch-max-miss-density=0` 与
`-prefetch-min-latency=15`，**没有 `-prefetch-top-n`**。

| 项 | 数 |
|---|---|
| 带 profile 的函数 | 4（`master` 43、`spec_qsort` 56、`primal_bea_mpp` 28、`cost_compare` 8） |
| profiled loads | 135 |
| candidate 行 | 65 |
| dedup（同 cache line 合并） | 41 |
| **placed** | **2** |
| **rejected** | **63** |
| 唯一 (位置, count, avg) | 46 |
| `cachemiss ≥ 0.20` 的 candidate/placed 行 | **33**，其中 placed **2** |

放置的两条：`pbeampp.c:132`（count=154679 avg=42 miss=0.267）、
`pbeampp.c:105`（count=154 avg=65 miss=0.390）。
两条都在 `primal_bea_mpp`，都不是缺失最重的。

**放置数在打补丁前后都是 2**，这是本次改动只是诊断、没有改行为的证据。

### 18.4 结果：`reason=` 直方图

| reason | 层 | 条数 | 那一行是什么 |
|---|---|---|---|
| `Distance@5056` | loop | **37** | `tryIndirectPlacement()` 第一行，`analyzeIndirectAccess()` 返回 false |
| `Safety@5336` | chain | 17 | Direction A：`analyzeCalleeSlice()` 失败 |
| `Safety@5157` | loop | 3 | `classifyIVBound()` 给出 `IVBoundRoute::None` |
| `Safety@6917` | callee | 2 | Layer 2：`shouldPartialInline()` 拒绝 |
| `Distance@5380` | chain | 2 | Direction A：`InsnsBetween < MinInsns`，提前量不够 |
| `Profit@5577` | loop | **1** | `isProfitable()` 的 `Benefit > Overhead × 1.5` |
| `Distance@5250` | loop | 1 | `strideCoveredByHardware()`，步长不足一条 cache line |

`Budget` 一条都没有——预算 40 条指令一次都没耗尽过。

### 18.5 高缺失候选的去向：一边倒

把 `cachemiss ≥ 0.20` 的候选单独拎出来，**它们的拒绝原因全部是
`Distance@5056`**，无一例外。`avg ≥ 200` 周期的逐条：

| 位置 | 层 | count | avg | miss | reason |
|---|---|---|---|---|---|
| `psimplex.c:189` | loop | 5 | 394 | 1.000 | `Distance@5056` |
| `pbla.c:60` | loop | 68 | 345 | 1.000 | `Distance@5056` |
| `pbla.c:73` | loop | 9 | 345 | 1.000 | `Distance@5056` |
| `pbla.c:60`(另一处内联) | loop | 68 | 345 | 1.000 | `Distance@5056` |
| `pbla.c:60` | loop | 75 | 306 | 0.514 | `Distance@5056` |
| `pbla.c:60`(另一处内联) | loop | 75 | 306 | 0.514 | `Distance@5056` |
| `pbla.c:70` | loop | 53 | 289 | 0.320 | `Distance@5056` |
| `pbla.c:72` | loop | 21 | 289 | 0.333 | `Distance@5056` |
| `pbla.c:70`(另一处内联) | loop | 53 | 289 | 0.320 | `Distance@5056` |
| `pbla.c:72`(另一处内联) | loop | 21 | 289 | 0.333 | `Distance@5056` |

### 18.6 结论

**505 不是被阈值饿死的，是被地址分析饿死的。**
`analyzeIndirectAccess()` 拿不下这些地址，于是 `tryIndirectPlacement()` 在
第一行就返回，后面的距离、成本、收益、预算全部没有被问到。
`Profit` 只拒了 1 条，`Budget` 拒了 0 条。

这条结论有两个直接后果：

1. **交接文档 §7.8 第 2、3 条（`isProfitable()` 里 `Count` 两边约掉、
   `FastBaseline=4` 与 `MaxLatency` 钳位）对 505 不产生任何影响。**
   它们改的是闸门刻度，而 505 的候选根本没走到那些闸门。
   这两条仍然是真问题，但它们的适用范围只有 523 那一侧。
2. 523 的"猛插"和 505 的"不插"**不是同一个毛病的两面**。前者是缺一道字节距离闸门
   （§17.9），后者是地址分析覆盖不到指针追逐的形状。两者要分开做。

### 18.7 一个附带发现：计数器的名字是错的

`analyzeIndirectAccess()` 失败记的是 `NumSkippedDistance`，但它失败的原因与距离
无关——它是地址分解不出来。37 条里的每一条都被记在了一个误导性的类别下。
在没有 `@行号` 之前，这 37 条会被读成"距离算不出来"，从而把排查引向距离模型，
而真正的问题在地址分析。**这正是只有类别、没有位置的计数器会造成的误导**，
也是这次把行号一并打出来的理由。

### 18.8 这一节推翻/更新了什么

- **交接文档 §7 第 5 条**"505.mcf_r 只有 3 条插入，这个反常现象还没有解释"——
  现在解释了：63 条拒绝里 37 条（含全部高缺失候选）卡在 `analyzeIndirectAccess()`。
  顺带更正插入条数：本轮实测是 **2** 条，不是 3 条。
- **没有推翻 §17 的任何结论**。§17 讲的是 523，这一节讲的是 505，两组数据不冲突。

### 18.9 下一步

1. 看 `pbla.c:60` / `pbla.c:70` 这几条 load 的地址在 IR 里到底长什么样，
   以及 `analyzeIndirectAccess()` 在哪一步放弃。这是纯读代码 + 一次
   `-print-after` 的工作，不需要测量。
2. §17.9 那条字节距离闸门（523 那一侧）照原计划做。
3. 这次的诊断行让"哪一道闸门"成为可测量的量，后续每一次覆盖率改动都可以用
   同一张直方图前后对比来验收，不必反汇编。

---

## 19. 给 `tryIndirectPlacement()` 补字节距离闸门：落地前的普查（2026-09-17）

### 19.1 问的是什么

§17.9 用反汇编证实：523.xalancbmk_r 上 loop 层的 `DirectionBIndirect` 放置点
每次迭代付 8 条指令发一条预取，而预取的字节距离普遍不足一条 cache line
（`ValueStore::contains` 里是 7 × 8 = 56 字节 < 64），取的是自己已经踩着的那条线。
根因是 `tryIndirectPlacement()` 整条路径把距离**从头到尾按迭代数携带**，
从不换算回字节，而唯一那道 cache line 闸门 `strideCoveredByHardware()`
只挂在 AddRec 和 promote 两条路径上。

本节要回答的是：补上这道闸门之后，**在真实插入点上它到底拒了什么、放过了什么**。
spec 与 plan 见 `docs/superpowers/specs/2026-09-16-indirect-line-distance-design.md`
和 `docs/superpowers/plans/2026-09-16-indirect-line-distance.md`。
单一变量是 `-prefetch-indirect-line-gate`（本次提交里默认仍为 `false`）。

### 19.2 正确性

- 新 lit `llvm/test/Transforms/UniversalDataPrefetch/indirect-line-distance.ll`：
  同一份 profile、同一个 `datadist=18`，`i64` 元素（144 字节）必须放置、
  `i8` 元素（18 字节）必须以 `reason=ByteDistance@` 拒绝；闸门关时两者都放置。
  **不打补丁时 FAIL 已证明**：把闸门条件改成 `if (false && PrefetchIndirectLineGate)`
  重建后该文件 FAIL，恢复后 PASS。
- `llvm/test/Transforms/UniversalDataPrefetch/`：**97/97**（96 旧 + 新文件）。
- `llvm/test/CodeGen/AArch64/`：3536 个测试，**3431 passed / 0 failed /
  2 expectedly failed**。第一次跑时有 19 个失败，与本改动无关：9 个 `cgdata-*`
  需要 `llvm-cgdata`、另外 10 个（`dbg-*-tag-offset` ×4、`debug-info-sve-*` ×2、
  `hwasan-prefer-fp`、`sign-return-address-cfi-negate-ra-state`、
  `wrong-callee-save-size-*`、`xray-custom-log`）需要 `llvm-dwarfdump`，
  而这两个工具**根本没在 `build_relase/` 里建过**。建出来之后全绿——
  连交接文档里记的两个"既有失败"（`O0-pipeline.ll`、
  `arm64-opt-remarks-lazy-bfi.ll`）现在也不出现了。

### 19.3 命令

```bash
cd /home/lzy/speccpu2017
upf_tools/scripts/dump.sh 523.xalancbmk_r upf_opt \
  -Wl,-mllvm,-prefetch-indirect-line-gate=false   # 同理 =true
upf_tools/scripts/dump.sh 505.mcf_r upf_opt \
  -Wl,-mllvm,-prefetch-indirect-line-gate=false   # 同理 =true
```

`cl::opt` 取最后一次出现，所以追加的旗标覆盖归档命令里已有的。
四次都是完整 ThinLTO 链接，跑之前 `pgrep -c specperl` 为 0。
原始 dump 在 `/tmp/upfdump/{523,505}.gate_{false,true}.txt`。

### 19.4 结果

| | placed | rejected | 其中 ByteDistance |
|---|---|---|---|
| 523 闸门关 | 27 | 539 | 0 |
| 523 闸门开 | **19** | 547 | **15** |
| 505 闸门关 | 2 | 63 | 0 |
| 505 闸门开 | 2 | 63 | 0 |

`reason=` 直方图（523）：`Distance` 485 → 482，`Profit` 38 → 36，
`Safety` 15 → 14，`Budget` 1 → 0，新增 `ByteDistance` 15。
15 次拒绝只换来净少 8 个放置点，因为其中 7 个站点本来就会被后面某道闸门拒掉，
现在只是提前在这里被拒，类别从 `Distance`/`Profit`/`Safety`/`Budget` 转了过来。

净少的 8 个 = 消失 10 个、新增 2 个：

**消失**（函数 → 站点）
- `ValueStore::contains`、`ValueStore::startValueScope`、
  `FieldActivator::startValueScopeFor` → `BaseRefVectorOf.c:250`
  —— §17.9 反汇编实测 +8.25e9 指令的就是这一组
- `RefVectorOf<ValueStackOf<int>>::~RefVectorOf` ×2 → `RefVectorOf.c:47`
- `IGXMLScanner::buildAttList`、`SAX2XMLReaderImpl::startElement`
  → `BaseRefVectorOf.c:242`
- `IGXMLScanner::buildAttList` → `IGXMLScanner2.cpp:146`
- `XPathMatcher::startElement` → `XPathMatcher.cpp:160`
- `XPathMatcher::endElement` → `XPathMatcher.cpp:302`

**新增**（腾出预算后同一函数里换了更远的候选）
- `ValueStore::contains` → `ValueVectorOf.c:217`
- `FieldActivator::startValueScopeFor` → `IC_Field.hpp:61`

放置距离直方图（`datadist`，关 → 开）：
`1: 4→1`、`2: 3→1`、`4: 1→1`、`5: 2→0`、`6: 1→0`、`7: 1→0`、
`13/16/26/31/57/64: 不变`、`128→0`、新增 `40` 和 `256`。
**注意 `datadist` 不是字节距离**——另一个因子是元素宽度，而 dump 不打印它。
所以 1、2、4 上活下来的那几个，要么是宽元素本来就跨过了一条线，
要么是距离根本不是定值（真正的 `b[a[i]]`，闸门按设计保持沉默）。
本次普查没有把这两类分开。

### 19.5 闸门关 == 打补丁前

把两侧 dump 里的决策行抽出来排序后对比：

```bash
grep --text -oE '\[Prefetch\] (placed|rejected) in [^ ]+ for [^ ]+ layer=[a-z]+' \
  | sort
```

**566 行，完全一致。** LTO 链接是每个 backend 线程各写各的 stderr，
整行逐字节 diff 会看到交错乱码（`0[Prefetch]`、`Function: [Prefetch] candidate in ...`），
必须按抽取 + 排序后的决策子串比，这是本节的一个方法学教训。

### 19.6 一处必须记下来的出入

本次普查闸门关时是 **27** 个放置点、全部 `layer=loop`；
而 §17.4 记的是 **58**（chain 49 + loop 9 + cross-function 0），
§17.9 说的是 **11** 个 loop 层放置点。三个数字互不相同。
归档的 `upf_opt` 链接命令显然与 §17.4/§17.9 当时用的不是同一条
（那两节之后翻过两次默认值、也重建过 benchmark）。

**这不影响本节的结论**：off/on 两侧是同一条命令、同一次运行、同一个二进制树，
前后对比仍然是单一变量。但它意味着 plan 里原先写的验收口径"11 → ≤2"无从对照，
已按实测数字改写成"27 → 19，其中 15 次 ByteDistance 拒绝"。
同时它把一个更早的问题重新提出来：**§17.4 的 58 处放置点这个数字本身需要复核**，
在它被复核之前，不要再拿 §17.4/§17.9 的绝对条数和后续任何普查相减。

### 19.7 结论与下一步

- 闸门按设计工作：只在字节距离是定值且不足一条 cache line 时开火，
  真正的 `b[a[i]]` 不受影响，505 这个纯指针追逐的对照组一条都没动。
- 它精确命中了 §17.9 用反汇编点名的那一组站点。
- **默认值本次仍为 `false`**。翻默认需要 523 的 A/B（n=10、绑核 383、ABBA），
  按 §19.8 补上；那是本节的测量另一半，跑完之前这里只是一次静态普查。

### 19.8 A/B：闸门关 vs 闸门开（n=10，绑核 383，ABBA）

```bash
cd /home/lzy/speccpu2017
upf_tools/scripts/pair_knob.sh 523.xalancbmk_r 10 \
  lgoff "--define linegate=false" lgon "--define linegate=true"
```

config 里新增 `%ifdef %{linegate}` 块（off 值是 `-prefetch-verbose-dump` 这个真旗标，
不是空串——空 `%define` 不在这个预处理器的承诺范围内），九条 upf 链接线都挂上
`%{linegateflag}`。两侧各自 label、各自 build 目录，各建一次，之后只跑不建。

**原始轮次（秒，越小越快）**

| 轮 | lgoff | lgon | | 轮 | lgoff | lgon |
|---|---|---|---|---|---|---|
| warm-up（丢弃） | 214 | 207 | | 6 | 214 | 206 |
| 1 | 214 | 206 | | 7 | 210 | 204 |
| 2 | 211 | 206 | | 8 | 212 | 205 |
| 3 | 213 | 206 | | 9 | 217 | 206 |
| 4 | 210 | 204 | | 10 | 211 | 207 |
| 5 | 212 | 204 | | | | |

中位数 212 → 206。**配对 +3.30%（闸门开更快），95%CI [+2.65%, +3.96%]，10/10 轮同向**，
符号检验 p≈0.002。

**两侧确实是两个不同的二进制**——这是核对过的，不是假设（§11.10 的教训是链接失败
仍返回 0，那一侧会沿用旧可执行文件）：两份 `make.out` 里分别带
`-prefetch-indirect-line-gate=false` / `=true`，md5 不同，链接进去的 `prfm/prfum`
**115 → 111**。另：一次构建只花 9 秒是正常的，`-flto=thin` 下 757 个 `.o` 只是发
bitcode，真正的工作在 384 路并行的后端链接里。

### 19.9 零差异对照：这台机器在 523 上的配对底噪

同一个脚本、同一套协议、**两侧都是 `linegate=false`**，只有 label 不同：

```bash
upf_tools/scripts/pair_knob.sh 523.xalancbmk_r 10 \
  ctlA "--define linegate=false" ctlB "--define linegate=false"
```

| 轮 | ctlA | ctlB | | 轮 | ctlA | ctlB |
|---|---|---|---|---|---|---|
| warm-up（丢弃） | 214 | 216 | | 6 | 216 | 211 |
| 1 | 215 | 214 | | 7 | 215 | 211 |
| 2 | 213 | 215 | | 8 | 213 | 211 |
| 3 | 212 | 213 | | 9 | 213 | 216 |
| 4 | 214 | 212 | | 10 | 214 | 213 |
| 5 | 215 | 212 | | | | |

**配对 +0.56%，95%CI [−0.30%, +1.42%]，3/10 轮反向。区间包含零。**

两个区间不相交，最近的两端相差 1.2 个百分点。所以 §19.8 的 +3.30% 是效应而不是噪声。

**顺带更正一把尺子的用法。** §11.8 记的"绑核底噪 2.8%"是**同一二进制单次运行时间的
跨度**，不是配对差的半宽；ABBA 配对正是为了消掉这部分而设计的，实测在 523 上把它压到
±1.4%（半宽 0.86%）。拿 2.8% 去卡一个配对差的 CI 下界是把尺子用错了对象——正确的做法
是本节这种同协议零差异对照。这不推翻 §11.8 的数字，只限定它适用的对象。

### 19.10 结论

- **闸门开在 523.xalancbmk_r 上快 3.30%**（n=10，10/10 同向，对照组 CI 含零）。
- 它精确命中 §17.9 用反汇编点名的那组站点：拒掉的 15 处全部是字节距离不足一条
  cache line 的 cloned-slice 预取，包括 `ValueStore::contains` 那一组。
- 505.mcf_r 的普查一条没动，说明它没有误伤真正的 `b[a[i]]`。
- 按 §5.2 写下的条件，**翻默认的证据已经齐了**：正结果 + 别处不误伤的普查 + 测量先于
  翻默认写进记录。翻默认本身是下一个单独提交，形状同 `a956a5b4c78a` / `64f8c3c081c1`。

### 19.11 下一步

1. ✅ 翻默认（单独提交 `4672c1a03d62`）。
2. ✅ **重测 523 upf vs base**——已跑，见 §19.12。~~§17 的起点是"523 开预取器比不开慢
   1.37%"；这一侧现在快了 3.30%，很可能已经反超，但那是推算不是测量。跑出来之前，
   §17.9 的结论只能说"这一项开销已消除"，不能说"523 上预取器已经赚钱"。~~
   **实测反超成立：+2.66%，CI [+2.01%, +3.31%]，10/10 轮同向。**
3. §17.4 的"58 处放置点"与本轮普查的 27 对不上（§19.6），复核之前不要拿两者相减。
   **原因已在 §20.4/§20.6 查明**：523 这个规模上单次 dump 普查的行计数本身就有
   约 ±10% 的随机误差（并行后端往一个 stderr 写，行被截断丢失），两个数都不精确。

### 19.12 523 upf（闸门开、当前默认）vs base：预取器第一次在一个子项上赚钱（2026-09-17）

§19.8 量的是闸门这一个变量（upf 关闸门 vs upf 开闸门）。它不回答 §17 提出的那个问题：
**开预取器到底比不开快还是慢。** 那需要另一侧是 base，是另一次测量。

```bash
cd /home/lzy/speccpu2017
unset ANTHROPIC_API_KEY
bash upf_ab.sh 523.xalancbmk_r 10 "" "--define upf --define linegate=true"
```

A=base（`cpuxalan_r_base.upf_a`），B=upf 开闸门（`cpuxalan_r_base.upf_b`）。两侧各自
`--define tag`、各自 label，`check_two_binaries()` 核对过两个 exe 都存在且 md5 不同
（§17.1a 修掉的那个坑）。绑核 383，ABBA，弃预热。

**原始轮次（秒，越小越快）**

| 轮 | base | upf | | 轮 | base | upf |
|---|---|---|---|---|---|---|
| warm-up（丢弃） | 212 | 208 | | 6 | 218 | 208 |
| 1 | 213 | 210 | | 7 | 216 | 210 |
| 2 | 215 | 208 | | 8 | 215 | 209 |
| 3 | 213 | 207 | | 9 | 214 | 209 |
| 4 | 213 | 209 | | 10 | 214 | 210 |
| 5 | 214 | 208 | | | | |

中位数 214 → 209。**配对 +2.66%（upf 更快），95%CI [+2.01%, +3.31%]，10/10 轮同向。**

§19.9 的同协议零差异对照是 +0.56%、CI [−0.30%, +1.42%]，两个区间不相交，最近的两端
相差 0.59 个百分点。所以这是效应不是底噪。

**这是本项目第一个"预取器在某个子项上相对 base 显著更快"的测量结果。** 在此之前
每一组 base vs upf 要么跨零（§17.2 的 `trip523` / `trip502` / `both520`），要么显著
为负（`hl523` −1.04%、`rebase_new` −1.37%）。

#### 19.12a 一处必须守住的口径：+2.66% 和 −1.37% 不能相减

看上去 −1.37% + 3.30% ≈ +1.9%，和 +2.66% 差着 0.8 个百分点，很容易去解释这个差。
**不该解释，因为这两个数根本不是同一个实验的两端：**

- `rebase_new.log` 的 −1.37% 是在配置把 `-prefetch-profile-trip-count` 钉死成 false
  的情况下测的（§17.1b、交接文档 §5 更正）。今天这一侧那个旗标是 true。
- 两次测量隔着 09-16 到 09-17，中间这台机器上还跑过别的负载（§5 记过 523 上带离群值
  的同二进制底噪能到 8%）。
- 中间还落了 `512ff23ff65e`（闸门本身）与 `4672c1a03d62`（翻默认）之外的 `ed86211e9187`
  （dump 的 reason 行，只影响诊断输出）。

单变量的闸门效应是 §19.8 的 **+3.30%**，那一组两侧只差 `-prefetch-indirect-line-gate`。
本节的 **+2.66%** 是"当前默认值整体 vs base"。引用时必须说清是哪一个口径，
把两个数相减得到的任何第三个数都没有实验支持它。

#### 19.12b 这一节推翻/更新了什么

- **推翻 §17 标题里的前提"523 相对 base 是 −1.37%"对今天的适用性。** §17 的归因
  （523 不是内存受限子项、预取器多发 +1.114% 指令）仍然成立并且正是本次反超的原因；
  被推翻的只是那个结论数，它属于 2026-09-16 那个构建。
- **更新交接文档 §0** 的"没有任何一个子项被证明有正收益"——现在有一个了，是 523。
- **不外推。** 523 能反超是因为它的退化来源被闸门整段删掉了，那组站点是 523 特有的
  （§17.9 反汇编点名的 `ValueStore::contains` 等）；502/505 的普查里闸门几乎没动东西。
  500/505/520/525/531/541/557 的 base vs upf 至今一组都没测过，本节不对它们说任何话。


## 20. 非常量步长：505.mcf_r 普查，以及一把一直在用的尺子其实不可复现（2026-09-17）

问的是：`analyzeIndirectAccess()` 放松 `SCEVConstant` 步长要求之后（spec
`docs/superpowers/specs/2026-09-17-nonconstant-indirect-step-design.md`，
选项 `-prefetch-nonconstant-indirect-step`，默认 false），505 那个最高权重的
被拒候选 `pbeampp.c:135` 是否真的被放出来，别处是否被误伤。

原始工件：`upf-measurement/results/505_ncstep_census.log`（汇总、二进制指纹、
523 对照），`505_ncstep_census_off.txt` / `505_ncstep_census_on.txt`（两份完整 dump）。

### 20.1 第一次普查是空的，原因是链接器没重建

第一次普查 off/on 两侧的 reason 直方图逐字节相同，`pbeampp.c:135` 照旧
`reason=Distance@5260`。补丁没问题，**重建漏了**：

```
build_relase/bin/opt   2026-09-17 18:13:49   ← 含最后一次修复
build_relase/bin/lld   2026-09-17 17:25:45   ← 不含
```

最后一次修复之后只跑了 `ninja opt`。`dump.sh` 是 `-Wl,-mllvm,` 走 lld 的 LTO
后端，所以那次普查跑的是**打补丁前的 pass**。识别它的线索是拒绝行号：普查报
`Distance@5260`，而当前 `opt` 报 `Distance@5275`，差 15 行正是这次改动的行数。
把新 `opt` 直接跑在 505 的 `pbeampp.o` 位码上，`pbeampp.c:135` 就是 `placed`。

这是"链接失败仍返回 0"（§11.10、交接文档 §5）的同族陷阱：**普查照样出数，只是
出的是旧 pass 的数。** `ninja opt` 只够跑 lit；任何普查或 SPEC 测量都必须
`ninja clang lld`。

### 20.2 505.mcf_r 普查（重建 lld 之后）

```bash
cd /home/lzy/speccpu2017 && unset ANTHROPIC_API_KEY
for V in false true; do
  bash upf_tools/scripts/dump.sh 505.mcf_r upf_opt \
    -Wl,-mllvm,-prefetch-nonconstant-indirect-step=$V
done
```

| | off | on |
|---|---|---|
| candidate | 65 | 65 |
| **placed** | **2** | **4** |
| reason=Distance | **40** | **38** |
| reason=Safety | 22 | 22 |
| reason=Profit | 1 | 1 |

少掉的 2 条 `Distance` **恰好就是两条 `pbeampp.c:135`**。按 file:line 逐行 diff，
其余 23 个站点全等：`pbla.c` 11 条、`treeup.c` 4 条、`psimplex.c` 8 条、
`pbeampp.c` 其它 9 条，一条不动。

这正是 spec 预言的形状——`pbla.c`/`treeup.c` 是指针追逐，
`analyzeIndirectAccess()` 在 `if (!FoundIV)` 拒掉它们，跟步长怎么表示无关，
放松步长不可能救到它们。普查证实了这个论断，没有出现"放松一个条件顺手放过一片"。

新增的两个放置点是同一个候选的两级：`arc->tail`（`datadist=18 iter=25`）和
`arc->head`（`datadist=27 iter=17`），都在 `for.body40`。

**二进制层面**（`upf_tools/scripts/dump.sh` 写到 `/tmp` 的 `bin1`）：off 两次链接
字节相同（sha `7ca79184…`），2 条 `prfm`；on 是 6 条。新增的预取真的进了可执行
文件，没有落在 ThinLTO 导入副本里（skill 里记的那个 1990→15 的坑）。

### 20.3 发出的代码就是 spec 承诺的一条 `xor`

真实 505 循环，不是缩减样例：

```llvm
preheader:   %step_neg = icmp slt i64 %20, 0
for.body40:  %iv_advanced = getelementptr i8, ptr %arc.0214, i64 %22
             %iv_limit    = getelementptr i8, ptr %loop_bound, i64 %23
             %bound_check = icmp ule ptr %arc.0214, %iv_limit
             %bound_dir   = xor i1 %bound_check, %step_neg     ; 唯一新增
             %safe_iv     = select i1 %bound_dir, ptr %iv_advanced, ptr %loop_bound
```

循环体内没有任何 `sub i64 0,`：偏移和它的负值都在循环外展开。常量步长的钳位在
头部本来就发 `%iv_advanced`/`%iv_limit`/`%bound_check`/`%safe_iv` 这四条，所以
增量精确是一条 `xor`。§19 刚刚证明"退化来源是每迭代多出的指令"，这一条的账因此
必须算清楚，而它算得清。

### 20.4 523 对照：旗标对二进制毫无影响，但 dump 普查本身不可复现

先看到 523 的 placed 从 19 变 18，于是用**同一个旗标**再跑一次普查：

| 523 普查 | candidate | placed | rejected |
|---|---|---|---|
| off 第一次 | 490 | 19 | 479 |
| off 第二次（同旗标） | 518 | **16** | 499 |
| on | 467 | 18 | 442 |

同旗标两次的 diff 有 **204 行**，计数在几十个跟步长毫无关系的函数里随机上下漂。
所以"19→18"不是效应。根因：**384 路并行 ThinLTO 后端往同一个 stderr 写 dump，
`errs()` 不做跨线程行原子，行被互相截断并丢失，每次链接丢的不一样。**

换用确定性的量——off、on、off 三次链接：**三个二进制 sha256 完全相同**
（`a3ada5ed…`），各 22 条 `prfm`。旗标在 523 上是彻底的 no-op，对照干净。

### 20.5 结论

- **验收通过。** `pbeampp.c:135` 从 `reason=Distance@` 变成 `placed`，
  `Distance` 只掉 2（就是它自己），`pbla.c`/`treeup.c` 的拒绝原位不动，
  523 二进制字节不变，每迭代代价一条 `xor`。
- ~~**默认仍然是 false。**~~ **已于 2026-09-18 翻成 true，见 §20.7/§20.8。**
  当时的理由是：这个改动是往二进制里**加**指令，"放置点变多"本身不是好消息，
  翻默认要等 505.mcf_r 的配对 A/B 越过同协议零差异对照，形状照 §19.8/§19.9。
  那一条已经满足（+3.78% 对 +0.21%，两区间不重叠），并且另外八个子项逐个证明
  是 no-op。
- 505.mcf_r **至今没有任何 base vs upf 的测量**，那是另一个数、另一次排队。

### 20.6 这一节推翻了什么

**大项目的单次 dump 普查计数不是精确数。** 523 上同旗标两次相差 3 个 placed、
20 个 rejected、28 个 candidate，约 ±10%。凡是引用 523 单次普查逐点计数的地方
都要按这个精度重读：

- **§17.4 的"58 处放置点"**、§19.6 里与它对不上的"27"——两个数都是单次读数，
  §19.11 第 3 条说的"复核之前不要相减"现在有了具体原因，而且比原先想的更严重：
  不是两次构建之间变了，是同一次构建里这个数就不稳。
- **§19.8 里的"链接进去的 `prfm/prfum` 115 → 111"不受影响**，那是从二进制数的，
  是确定性的量。本节的教训正好是二者的分界：**dump 行计数不可复现，二进制指纹
  和 `prfm` 计数可复现。**
- 505 不受影响：它模块少，两次 off 普查逐行相同。

整改办法（~~尚未实施~~ **已实施，见 §20.9**）：给 `upf_tools/scripts/dump.sh`
拼命令处加 `-Wl,--thinlto-jobs=1`，普查即可复现，代价是一次链接变慢；并在收尾
输出里附上 `sha256sum` 与 `prfm` 计数，让每次普查自带一个确定性的旁证。

⚠️ **本节"约 ±10%"这个说法的性质被 §20.9 修正了**：并行普查不是在真值附近抖，
是**单向地少数**（丢行只会丢，不会多），所以每一个并行读数都该当作下界。

### 20.7 505.mcf_r 的 A/B：开这个选项快 3.78%（2026-09-17 夜）

问的是唯一一件事：在 505.mcf_r 上把 `-prefetch-nonconstant-indirect-step` 从
false 翻到 true，快了还是慢了。单一变量就是这个旗标——两侧同一棵 `build_relase`、
同一份 `upf_profiles/505.mcf_r.afdo`、其余八个旗标逐字相同。配置里新加的第六个
`%ifdef` 块保证"关"那侧发出去的是 `-prefetch-verbose-dump` 这条无害旗标而不是空串
（空的 `%define` 不保证展开成空）。

```
bash upf_tools/scripts/pair_knob.sh 505.mcf_r 10 \
     ncoff "--define ncstep=false" ncon "--define ncstep=true"
```

用 `pair_knob.sh` 而不是 `upf_ab.sh`：后者的 `check_two_binaries()` 见两侧 md5
相同就中止，而那正是下面零差异对照要的形状。`pair_knob.sh` 里 A 侧是参照，
**正号 = B 更快 = 开这个选项更快**。`taskset -c 383` 由配置的 `submit` 行钉住，
弃一轮预热，ABBA 交替。

原始轮次（秒，`upf-measurement/results/505_ncstep_ab.log`）：

| 轮 | 预热 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 中位数 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| ncoff（关） | 392 | 384 | 381 | 379 | 384 | 387 | 387 | 384 | 381 | 386 | 389 | 384 |
| ncon（开） | 371 | 371 | 371 | 370 | 368 | 371 | 368 | 370 | 371 | 369 | 368 | 370 |

**配对 +3.78%，95%CI [+3.02%, +4.53%]，10/10 轮同向**（符号检验双侧 p=0.002）。

同协议零差异对照（`505_ncstep_control.log`，两侧都 `ncstep=false`，同 n、同
ABBA、同预热）：

| 轮 | 预热 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 中位数 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| ctlA | 389 | 386 | 388 | 389 | 379 | 384 | 379 | 382 | 385 | 385 | 382 | 384.5 |
| ctlB | 381 | 379 | 383 | 385 | 380 | 381 | 384 | 385 | 387 | 383 | 384 | 383.5 |

**配对 +0.21%，95%CI [−0.52%, +0.94%]，5/10 轮反向**——符号来回摆，正是对照该有
的形状。

**验收（§19.12 给 523 线闸定的同一条门槛）：两个区间不重叠**，间隙 2.08 个百分点
（+3.02 vs +0.94）。过了。

三件值得单独记的：

1. **这个对照比原计划更严，因为它不是同一个二进制。** 四个 exe 的 md5 两两不同，
   连 `ctlA`/`ctlB` 这对同旗标的也不同（119144 vs 119160 字节）——label 进了构建
   路径，ThinLTO 的 `.llvm.<modhash>` 后缀跟着变，布局就变了。所以 ±0.94% 这个
   区间里已经含了"重新链接一次带来的代码布局噪声"，而不只是运行间抖动。
   3.78% 站在这个更宽的底噪之外。
2. **二进制侧确定性地证实了单一变量。** `ncoff`/`ctlA`/`ctlB` 都是 **2 条
   `prfm`**，`ncon` 是 **6 条**，与 §20.2 普查的 2 → 4 个 `placed` 一致
   （一个 `placed` 可以展开成多条 `prfm`）。按 §20.6 的分界，这才是可复现的量。
3. **开了之后方差也塌了。** ncoff 跨度 379–389（10 秒），ncon 跨度 368–371
   （3 秒）。指针追逐的尾延迟被预取吃掉一部分，与"多发的那条 `xor` 没有可观测
   成本"是一致的。

**口径**：这是 upf 内部的 off vs on，**不是 base vs upf**。505 至今仍然没有任何
base vs upf 的数，"505 现在比 base 快"这句话还不能说。

### 20.8 其余八个子项：这个旗标是彻底的 no-op（2026-09-18）

翻默认之前要回答的问题：放开常量步长之后，别的子项会不会也多出放置点。会的话
每一个都得自己的 A/B——这个改动是往二进制里**加**指令，523 的退化史（§17.9）
就是"多发指令去抢一个不存在的池子"。

判据用二进制，不用 dump 行数（§20.6）。每个子项用 `dump.sh` 重放归档链接两次，
一次 `-prefetch-nonconstant-indirect-step=false`、一次 `=true`，比 `sha256sum`
与 `prfm/prfum` 计数。原始输出 `upf-measurement/results/505_ncstep_sweep.log`。

| 子项 | sha(off) | sha(on) | prfm(off) | prfm(on) | 判定 |
|---|---|---|---|---|---|
| 500.perlbench_r | 13d1f13e | 13d1f13e | 17 | 17 | no-op |
| 502.gcc_r | 60b023e4 | 60b023e4 | 395 | 395 | no-op |
| **505.mcf_r** | 64836060 | **692007ab** | 2 | **6** | **有效应** |
| 520.omnetpp_r | 5bb406f6 | 5bb406f6 | 1 | 1 | no-op |
| 523.xalancbmk_r | 9e2af92f | 9e2af92f | 22 | 22 | no-op |
| 531.deepsjeng_r | 4543d6ee | 4543d6ee | 0 | 0 | no-op |
| 541.leela_r | d0d748ce | d0d748ce | 7 | 7 | no-op |
| 557.xz_r | c34ff931 | c34ff931 | 2 | 2 | no-op |

**525.x264_r 走了另一条路**：它的 `build_base_upf_opt.0000/` 里**没有
`make.out`**，归档的链接命令不存在，`dump.sh` 无从重放。改用真实的
`runcpu --rebuild`，两侧 label 分别是 `upf_ncfalse` / `upf_nctrue`，rc 都是 0，
三个可执行文件都产出。这时 sha256 不能用了——label 长度不同，构建路径进了
ThinLTO 的模块哈希——所以改比反汇编：

- 三个 exe 的 `prfm` 计数两侧相同（x264_r 64、ldecod_r 0、imagevalidate_525 0）；
- `x264_r` 的反汇编去掉地址列之后**行数完全相同**（121749），只有 5470 行的操作数
  不同，逐条看都是 `adrp ... <pixel_avg_8x4.llvm.12506046326731372376>` 对
  `<...llvm.18290932794620253081>` 这种模块哈希差异；
- **助记符流逐行完全相同**（`diff -q` 通过）。

所以 525 也是 no-op，只是证明的方式不同。

**结论：这个旗标的影响面就是 505 一个子项。** 翻默认不需要再排八组 A/B。
这也顺带说明为什么 §20.2 的普查只在 505 上看得到东西——"步长是运行期值的间接
候选"这个形状在 CPU2017 的其余部分里根本不出现。

### 20.9 `dump.sh` 串行化：普查重新变成可复现的量（2026-09-18）

§20.6 留的整改做了：`upf_tools/scripts/dump.sh` 拼命令时加
`-Wl,--thinlto-jobs=1`，并留了 `DUMP_JOBS` 环境变量可以改回去（`DUMP_JOBS=0`
表示完全不加这个旗标，给只要 sha256 和 `prfm` 计数、不读 dump 正文的场合用，
§20.8 那一趟就是这么跑的）。

同一份归档链接命令、同一套旗标，串行跑两次：

| 523 普查（归档旗标：call-chain/cross-function/trip-count 全 false） | candidate | placed | rejected | sha | prfm |
|---|---|---|---|---|---|
| 串行第一次 | 566 | 19 | 547 | 9e2af92f | 22 |
| 串行第二次 | 566 | 19 | 547 | 9e2af92f | 22 |

**逐行 diff 0 行。** 对照 §20.4 那三次并行普查（candidate 490 / 518 / 467），
现在可以说得更准：

**并行普查不是在真值附近抖，是单向地少数。** 真值 566，三次并行读数 490、518、
467 全部偏低，因为 `errs()` 的行被互相截断之后整行丢失，不会凭空多出来。
所以此前所有并行 dump 的计数都应当读成**下界**，而不是"±10% 的估计"。
这修正了 §20.6 里"约 ±10%"那个说法的性质。

顺带把 §17.4 那个一直对不上的数重取了。§17.4 记的"58 处放置点"是在
call-chain 打开、trip-count 打开的条件下读的，而归档的 `upf_opt` 链接命令是那之前
的版本（三个旗标都是 false）——两个数从来就不是同一个条件。把今天的默认值显式
补回去再串行跑两次：

| 523 普查（今天的默认：call-chain/cross-function/trip-count/line-gate 全 true） | candidate | placed | rejected | sha | prfm |
|---|---|---|---|---|---|
| 串行第一次 | 1730 | **63** | 1624 | 757d1b5f | **111** |
| 串行第二次 | 1730 | **63** | 1624 | 757d1b5f | **111** |

逐行 diff 也是 0 行。**今天默认值下 523 的放置点是 63 个**，按层分是
**chain 57 / loop 6 / cross-function 0**。两件事跟着定下来：

- **§17.4 的"58"和 §19.6 的"27"都可以退休了。** 前者是并行下界（真值 63），
  后者是另一套旗标下的并行下界（那套旗标串行跑出来是 19 个 loop 层放置点）。
  §19.11 第 3 条"复核之前不要相减"到此解除——现在有可复现的数可以相减了。
- **111 条 `prfm` 与 §19.8 从二进制数出来的 111 完全吻合**，这是普查与二进制第一次
  对上账。
- **Layer 2（cross-function）在 523 上仍然是 0 条**，交接文档 §7 第 4 条那句
  "它今天是死代码"在可复现的数上再次成立。

### 20.10 505.mcf_r upf（当前默认）vs base：第二个相对 base 赚钱的子项（2026-09-18）

§20.7 量的是"非常量步长"这一个旗标（upf 关 vs upf 开）。它和 §19.8 一样，
不回答"开预取器到底比不开快还是慢"。505 至今一组 base vs upf 都没有，
交接文档 §7.8 第 6 条点的就是这个空洞。

```bash
cd /home/lzy/speccpu2017
unset ANTHROPIC_API_KEY
bash upf_ab.sh 505.mcf_r 10                                  # A=base，B=--define upf
bash upf_tools/scripts/pair_knob.sh 505.mcf_r 10 c2A "" c2B ""   # 紧接着的零差异对照
```

A=base（`mcf_r_base.upf_a`），B=upf 带今天的全套默认（`mcf_r_base.upf_b`：行闸门开、
非常量步长开，`68ea035dd453` 之后）。两侧各自 `--define tag`、各自 label，
`check_two_binaries()` 核对过 md5 不同。绑核 383，ABBA，弃预热。
原始工件：`upf-measurement/results/505_base_vs_upf.log`、`..._control.log`。

**原始轮次（秒，越小越快）**

| 轮 | base | upf | | 轮 | base | upf |
|---|---|---|---|---|---|---|
| warm-up（丢弃） | 370 | 372 | | 6 | 377 | 369 |
| 1 | 378 | 368 | | 7 | 379 | 369 |
| 2 | 382 | 377 | | 8 | 381 | 369 |
| 3 | 372 | 371 | | 9 | 375 | 368 |
| 4 | 378 | 368 | | 10 | 375 | 368 |
| 5 | 379 | 370 | | | | |

中位数 378 → 369。**配对 +2.09%（upf 更快），95%CI [+1.50%, +2.68%]，10/10 轮同向**
（符号检验 p = 2^-10）。

**同协议零差异对照**（同一晚紧接着跑，两侧都是 `--define upf`，只有 tag 不同）：

| 轮 | c2A | c2B | | 轮 | c2A | c2B |
|---|---|---|---|---|---|---|
| warm-up（丢弃） | 368 | 369 | | 6 | 372 | 371 |
| 1 | 371 | 369 | | 7 | 371 | 371 |
| 2 | 372 | 371 | | 8 | 371 | 368 |
| 3 | 371 | 371 | | 9 | 371 | 368 |
| 4 | 368 | 372 | | 10 | 371 | 371 |
| 5 | 371 | 372 | | | | |

**+0.13%，95%CI [−0.26%, +0.53%]**，2/10 轮反向。两个区间不相交，最近的两端相差
0.97 个百分点——比 §19.12 在 523 上拿到的 0.59 个百分点还宽。

**二进制侧的单变量确认**（两组跑完后只读取的）：

| exe | `prfm` | md5 前 12 位 |
|---|---|---|
| `mcf_r_base.upf_a`（A=base） | **0** | 6eef25aecb4c |
| `mcf_r_base.upf_b`（B=upf） | **6** | 8a37ac819f7e |
| `mcf_r_base.upf_c2A`（对照） | 6 | d6fba49b6ae2 |
| `mcf_r_base.upf_c2B`（对照） | 6 | b777de0963d3 |

0 vs 6 就是这一组的全部差别，6 与 §20.2 普查的"2 → 4 个放置点 / 2 → 6 条 `prfm`"
对上。对照两侧都是 6 条但 md5 不同——它们是两次独立链接的产物，所以那 ±0.53%
里已经含了代码布局噪声，这个对照比设计时打算的更严。

#### 20.10a 口径：+2.09% 与 +3.78% 不能相加也不能相减

§20.7 的 **+3.78%** 是 upf 内部 off vs on 的单变量数；本节的 **+2.09%** 是
"今天的默认值整体 vs 不开预取器"。两者方向一致、量级上也讲得通（6 条 `prfm`
里有 4 条是非常量步长放出来的），但它们的 A 侧不是同一个二进制，
**任何由两者相减/相加得到的第三个数都没有实验支持**，和 §19.12a 是同一条纪律。

#### 20.10b 一个重复出现的现象

本轮 base 侧的跨轮波动是 372–382（10 秒），upf 侧是 368–377（9 秒），
但 upf 的十轮里有七轮落在 368–370 这 3 秒内。§20.7 记过"开了非常量步长之后
方差从 10 秒塌缩到 3 秒"，这次在 base 对照里再次看到同样的形状：
**预取器不只是把中位数拉低，也把长尾收窄了。** 机制上说得通（内存等待的方差
比计算的方差大），但这仍然是观察不是结论，没有为它单独设计过测量。

#### 20.10c 这一节更新了什么

- **交接文档 §7.8 第 6 条兑现**：505 的 base vs upf 有数了，+2.09%。
- **§19.12"本项目第一个相对 base 显著为正的子项"仍然成立（523 是第一个），
  505 是第二个。** 交接文档 §0 里"没有任何一个子项被证明有正收益"那句话，
  现在要读成"有两个"。
- **仍然不外推。** 500/502/520/525/531/541/557 的 base vs upf 依旧没测过
  （502 只有 §17.2 那 8 轮未跑完的"持平"形状）。523 和 505 的收益来自两个
  完全不同的机制——523 是删掉有害放置点，505 是放出原本够不到的放置点——
  这两条都不能用来预测第三个子项。


## 21. 531/541/557 的覆盖率：531 那个零是过度确定的（2026-09-18）

问的是交接文档 §7.8 第 7 条挂了很久的那件事：**531.deepsjeng_r 一条预取都插不进去，
为什么没人看过。** 541 有 7 条 `prfm`、557 有 2 条，也一并普查，因为"插得少"和
"插不进去"未必是同一个原因。

```bash
cd /home/lzy/speccpu2017
for b in 531.deepsjeng_r 541.leela_r 557.xz_r; do bash upf_tools/scripts/dump.sh $b upf_opt; done
```

三次串行链接（§20.9 之后 `dump.sh` 默认 `--thinlto-jobs=1`，所以这些计数是可复现的
真值，不是并行普查的下界）。三个子项归档的链接命令里都**没有钉任何预取旗标**，
只有 `-enable-universal-prefetcher` / `-prefetch-profile-file` /
`-prefetch-verbose-dump` / `-prefetch-max-miss-density=0` / `-prefetch-min-latency=15`，
所以 pass 跑的就是今天的默认值（行闸门开、非常量步长开）——不存在 §17.1b 那种
被配置钉死的情况。原始工件：`upf-measurement/results/531_541_557_census.log`。

### 21.1 三个子项的总账

| 子项 | candidate | placed | rejected | 重链接二进制 `prfm` |
|---|---|---|---|---|
| 531.deepsjeng_r | 219 | **0** | 219 | 0 |
| 541.leela_r | 46 | 1 | 45 | 7 |
| 557.xz_r | 4 | 2 | 2 | 2 |

### 21.2 531 的零：两个互相独立的原因，任意一个单独成立就够

**原因一，九成候选根本不在 loop 层。** 219 个候选按层分是
**`callee` 199 / `loop` 20 / `chain` 0**，而这 199 个 Layer 2 候选里有
**196 个死在 Layer 2 的前两道门**：

| 拒绝点 | 条数 | 是什么 |
|---|---|---|
| `Safety@7248` | **180** | `shouldPartialInline()` 拒绝——**被调者是递归函数** |
| `Safety@7257` | 16 | `analyzeCalleeSlice()` 说切片不安全 |
| `Distance@5282` | 18 | `tryIndirectPlacement()` 第一行的 `analyzeIndirectAccess()` 失败（饿死 505 的同一道门，§18） |
| `Profit@5820` | 3 | `isProfitable()` 说不划算 |
| `Distance@5725` | 2 | 覆盖不到 `slowLatency` 的一半 |

按源码行看，最集中的四处是 `search.cpp:131`（35）、`search.cpp:963`（27）、
`search.cpp:841`（27）、`search.cpp:132`（22），全部是 `Safety@7248`。

**`Safety@7248` 是 `shouldPartialInline()` 里的递归检查**
（`UniversalDataPrefetch.cpp:3158`—`3168`：被调者体内只要有一条调用自己的指令
就返回 false）。531 是国际象棋引擎，这些候选的被调者是 `qsearch` 和 `search`，
**它们按定义就是递归的**——`qsearch` 在自己体内调用自己（`search.cpp:611` 等），
`search` 自调 26 处。所以这不是"某个调用点解析不出来"，是
**这一层撞上了这个子项的算法形状**。541 的 12 条 `Safety@7248` 同理：
leela 的 `UCTSearch::play_simulation` 也是自递归的（`UCTSearch.cpp:60`/`:67`）。

> ⚠️ **一处当场更正**：本节初稿把 `Safety@7248` 写成
> "`C.CallSite->getCalledFunction()` 返回空、调用点没有直接被调者"，
> 那是数错了行——`if (!Callee)` 那道门在 `:7242`，`:7248` 是它下面一道。
> 而且那个说法**在结构上就不可能成立**：Layer 2 候选只在
> `CB->getCalledFunction()` 非空且非声明时才会被建出来（`:2790`），
> 所以到放置阶段不可能再变成空。写下一个归因之前先问它能不能被构造出来，
> 比核对行号更省事。`0a70ba313026` 的提交信息里有这个错误说法，
> 由本节和 `0a70ba313026` 之后的更正提交负责纠正。

**原因二，531 里没有东西可以预取。** 219 个候选的 `cachemiss`
**最大值是 0.005**，L3 份额最大 0.005，`dram` 全部是 0。典型的一条：

```
[Prefetch] rejected in _Z7qsearchP7state_tiiii for search.cpp:294 layer=callee
  count=3489 avg=15 max=574 src=L1:0.996/L2:0.004/L3:0.000/dram:0.000
  tlbwalk=0.008 cachemiss=0.000 slowlat=574.0 exposed=4.4 reason=Safety@7248
```

它们被当成 delinquent load，靠的是 `max=574` 这种单点长延迟配上配置里的
`-prefetch-min-latency=15`；在 miss 率上它们是彻底的 L1 常驻负载。
**所以即使上面那五道门全开，531 也只会多发指令而不会少等内存。**

这一条要点名记下来：**`isDelinquentLoad()` 今天只看延迟（`avg` / `max`），
不看 `src` 分布**，于是"延迟长但全在 L1 命中"的候选可以一路走到放置逻辑跟前，
531 上它们没被放置纯属别的门碰巧拦下了。这正是 §17.9 在 523 上付出
+1.114% 指令买到的那种东西，只是那一次的直接原因是字节距离而不是 miss 份额。

### 21.3 541：一个放置点发七条 `prfm`，而 base 那侧有九条

541 的唯一放置点在 `GameState::play_move`，`stl_vector.h:367`
（`count=106 src=L1:0.830/L2:0.132/L3:0.038 tlbwalk=0.208 trip=63 dist=6`）。
反汇编显示**这 7 条 `prfm` 全部在这一个函数里**——三条定偏移
（`0x20f0` / `0x41e8` / `0x62e0`，相邻差约 8440 字节）加四条寄存器变址。
**交接文档 §7.8 第 7 条里"541 有 7 条 prfm"是一个放置点的产物，不是七个。**

45 条拒绝：`Distance@5282` 23 条、`Safety@7248` 12 条（同样是递归检查，
leela 的 `play_simulation` 自递归）、DirectionA 的
`analyzeCalleeSlice` (`Safety@5579`) 6 条与 `shouldPartialInline` (`Safety@5584`) 2 条、
`Profit@5820` 1 条、`Distance@2291` 1 条（trip count 折半之后仍短于
`PrefetchMinShortLoopDistance`）。候选按层分是 `loop` 25 / `callee` 12 / `chain` 9。

**普查之外的发现，比覆盖率本身要紧**：把归档的两个可执行文件数一遍，

| 子项 | base（`upf_base`）的 `prfm` | upf（`upf_opt`）的 `prfm` |
|---|---|---|
| 531 | 0 | 0 |
| **541** | **9** | **7** |
| 557 | 0 | 2 |

541 的 base 里那 9 条是 `LoopDataPrefetch` 发的。两个预取 pass 在 pass 流水线里是
`else if`，开 UPF 就把 `LoopDataPrefetch` 关掉，**所以 541 的 base vs upf 测的不是
"加不加预取"，而是"拿 LoopDataPrefetch 的 9 条换 UPF 的 7 条"**。这个陷阱此前只
以口头经验存在（记忆 `project_upf_disables_loopdataprefetch`），现在有了具体的子项
和具体的条数。531 是 0 换 0，557 是 0 换 2。

### 21.4 557：四个候选，其中唯一一个真在 miss 的权重是 2

557 全部只有 4 个候选。2 个放置，都在同一条 `liblzma/lz/lz_decoder.h:105`
（`count=7469 slowlat=678.9 exposed=30.0 trip=574`，两个距离 `datadist=85` 和 `54`），
正好对上二进制里的 2 条 `prfm`。2 个拒绝都是 `Distance@5282`。

其中 `lzma2_decoder.c:174` 是这三个子项 269 个候选里**唯一一个 miss 率像样的**
（`L1:0.000/L2:0.500/L3:0.500 cachemiss=0.500 tlbwalk=1.000 exposed=64.0`），
但它的 `count=2`——权重是噪声级，即使放置了也不会出现在任何计时里。

### 21.5 结论

- **531 的零不是覆盖率问题，是子项问题。** 它没有内存瓶颈可供利用
  （全套候选 `cachemiss ≤ 0.005`），同时 90% 的候选落在一条从未在任何子项上
  成功过的路径（Layer 2）。**不要给 531 排 base vs upf**：两侧 `prfm` 都是 0，
  那一组等价于再跑一次零差异对照。
- **Layer 2 的死因第一次有了具体位置，而且是一道可以讨论的闸门。**
  §15.4 和 §20.9 只知道它"哪儿都没插成"，现在知道它死在
  `shouldPartialInline()` 的递归检查（`UniversalDataPrefetch.cpp:3158`），
  在 531 上一家占掉 180/219，在 541 上占 12/45。
  **值得质疑这道闸门的必要性**：Layer 2 并不把被调者整个内联进来，它只把
  地址切片克隆到调用者的循环里，而切片是从**调用点的实参**算起的；
  被调者体内有没有自调用，跟"这段地址计算能不能提前算"没有明显关系。
  递归确实带来一件事——profile 里那条 load 的 count 是所有递归层次加起来的，
  提前量只覆盖最外层那一次调用——但那是收益估计的问题（`isProfitable()`），
  不是安全性问题，而这道闸门挡在安全检查里。
  **这是 Layer 2 从"死代码"变成"可能只是被一行过严的检查关着"的第一个线索**，
  但在有 spec、lit 和普查之前，它只是线索。
- **541 值得一组 base vs upf**，因为它量的是 9 条换 7 条这个真实替换；
  它的符号会直接影响"UPF 该不该和 `LoopDataPrefetch` 互斥"这个设计问题。
- **557 不值得**：两条 `prfm`、唯一有 miss 的候选权重是 2。

### 21.6 这一节更新了什么

- **交接文档 §7.8 第 7 条结案**（531/541/557 的覆盖率），§7 第 4 条
  （Layer 2 是死代码）补上死因位置。
- **§18 的结论扩大了适用范围**：`analyzeIndirectAccess()` 是 505 的头号拒绝原因，
  在 541 上同样是头号（23/45），在 557 上是全部（2/2）。它是整套里最贵的一道门。
- **不推翻任何已有小节。** 531 的 0 条 `prfm` 与此前的记录一致，这里补的是原因。

## 22. 541 无效应、普查选出 502、502 上测到第一次真实回退（2026-09-18）

§21 结尾留了两句话："541 值得一组 base vs upf"、"520 是全套最 DRAM 受限的子项"。
这一节把第一句跑完了（无效应），把第二句证伪了（520 一条都插不进去），
并在普查重新选出的子项上第一次测到**预取器本身造成的、越过噪声底噪的回退**。

### 22.1 541.leela_r：base vs upf 无效应，else-if 的换手不花钱

问的是什么：541 的 base 侧带着 `LoopDataPrefetch` 的 9 条 `prfm`，upf 侧是
`UniversalDataPrefetch` 在 `GameState::play_move` 上一个放置点展开的 7 条
（§21 普查）。两个 pass 是 `else if`，所以这一组量的不是"加预取"，
而是**拿 9 条换 7 条**。

```
n=10，ABBA，taskset -c 383，warm-up 丢弃（A=372 B=374）
A(base) 374 376 373 373 374 384 374 372 372 373   中位数 373.5
B(upf)  373 372 372 371 372 373 372 372 372 372   中位数 372
  配对 +0.64%（正=B 更快） 95%CI [+0.02%, +1.26%]  0/10 轮 B 更慢

同二进制零差异对照（同一台机器、同一晚、同一协议）
c2A 372 374 372 372 374 372 373 382 372 372   中位数 372
c2B 372 373 371 373 373 372 372 372 373 372   中位数 372
  配对 +0.32% 95%CI [-0.29%, +0.94%]  2/10 轮 c2B 更慢
```

**结论：无效应。** 效应的 CI 与对照的 CI 大面积重叠（+0.02%…+1.26% 对
−0.29%…+0.94%），按既定判据（两个区间必须不相交）不成立。
A 侧第 6 轮的 384 和对照 c2A 第 8 轮的 382 是同一种离群，说明这组数的上尾
本来就属于机器而不属于二进制。

**这推翻了一条一直记在交接文档里的担忧**：§21 和 memory 里都写着
"开 UPF 会把 LoopDataPrefetch 关掉，541/525 受影响"，隐含的意思是这个替换
可能是 541 上的损失来源。**现在量出来了：换手既不赚也不亏。**
`LoopDataPrefetch` 那 9 条 `prfm` 值 0。

### 22.2 四子项普查：谁值得排下一组 A/B

我原本准备的是 520.omnetpp_r，理由是"SPE datasource 解码修好之后，
520 是全套里最 DRAM 受限的子项（1.81%）"。**这个理由是错的**，
普查一跑就翻了。四个子项，全部用当晚的 `build_relase` 复放归档链接命令
（`dump.sh`，串行 ThinLTO），base 侧是同一条命令追加
`-Wl,-mllvm,-enable-universal-prefetcher=false` 重链一次：

| 子项 | 候选 | 放置 | upf 侧 prfm | base 侧 prfm | 净变化 |
|---|---|---|---|---|---|
| 500.perlbench_r | 4297 | 14 | 17 | 0 | +17 |
| 502.gcc_r | 28933 | 112 | 395 | 0 | **+395** |
| 520.omnetpp_r | 46 | **0** | 1 | 0 | +1 |
| 525.x264_r | — | — | — | — | 没有 make.out，无法复放 |

（这里的 prfm 数和放置点数属于 `upf_opt` 那套旗标，不是后面 A/B 实测的那套，
原因见 §22.4。定性结论——base 侧全是 0、502 是唯一的大net增量——不受影响。）

- **520 一条都没插成**：46 个候选、0 个放置、45 条拒绝（39 条卡在
  `analyzeIndirectAccess()`）。二进制里那 1 条 `prfm` 与 dump 对不上
  （0 placed 但 3 条 dedup 行，46−45=1 笔没有归属），**这个差 1 还没查**，
  将来做"放置数 vs prfm 数"的对账时要记得它。
  **520 不值得排 base vs upf**：它等价于再跑一次零差异对照。
- **500 的 base 侧重链在 census4 里报了 rc=127，是脚本 bug 不是链接失败**
  （见 §22.6 的坑），census5 修好后是 0 条。
- **502 是唯一一个真正的净增量**，而且是全套最便宜的子项（约 225 s 一轮）。

**但同时要记下一个反向信号**：502 那 112 个放置点，profile 全部是
`dram=0.000`，`cachemiss` 中位数只有 0.013。也就是说这些 load 延迟高
不是因为要去内存取。所以这一组与其说是"测预取能拿回多少"，
不如说是"测 253 条帮不上忙的预取要花多少"。

**这是"profile 的热负载和 pass 实际插预取的 load 几乎不相交"这条教训的第三次复现**
（前两次见 §18、§20）。我是从 "520 最 DRAM 受限" 推出 "520 值得测" 的，
而这个推理跳过了唯一有效的一步：先看 pass 到底插在哪儿。

### 22.3 502.gcc_r：−0.57%，第一次越过噪声底噪的回退

单一变量已从二进制侧核实，不是从旗标推断的：

| 二进制 | prfm/prfum | md5 前 12 |
|---|---|---|
| `cpugcc_r_base.upf_a`（A=base） | **0** | 414c930dd837 |
| `cpugcc_r_base.upf_b`（B=upf） | **253** | 69266f5171ff |
| `upf_c2A`（对照） | 253 | 45ea3eaf369b |
| `upf_c2B`（对照） | 253 | 149d14c929ea |

base 侧 0 条，所以这一组没有 541 那种换手污染，是干净的"加 253 条"对"不加"。

```
n=10，ABBA，taskset -c 383，warm-up 丢弃（A=227 B=228）
A(base) 227 227 227 227 227 225 226 227 227 228   中位数 227
B(upf)  229 229 228 228 228 228 228 228 228 227   中位数 228
  配对 -0.57%（正=B 更快） 95%CI [-0.91%, -0.24%]  9/10 轮 B 更慢（符号检验 p=0.021）

同二进制零差异对照（紧接着同一晚跑的）
c2A 228 228 227 228 228 228 228 228 228 228   中位数 228
c2B 228 228 228 228 228 228 227 228 228 228   中位数 228
  配对 +0.00% 95%CI [-0.15%, +0.15%]  1/10 轮 c2B 更慢
```

**两个区间不相交**（−0.24% 对 −0.15%，间隔约 0.09 pp），按既定判据成立。
**这是到目前为止第一次测到预取器本身带来的真实回退**，
而且落在全套里插入点最多的子项上。

**幅度必须打折读。** SPEC 报的是整秒，实测差异恰好就是 227→228 这一格，
点估计本身的分辨率就有 ~0.44%。方向由符号检验（9/10，p=0.021）和对照
（1/10）共同支撑，是可信的；**但 "−0.57%" 不该被引用成精确到小数点后两位的量**，
应读作"大约慢一秒"。这一点与 §11 记的"本机分布不正态、众数反复出现"是同一回事，
只是这次子项太快，整秒粒度直接顶到了效应的量级。

### 22.4 方法错误：普查复放的标签必须和 A/B 的标签一致

§22.2 的普查复放的是 `build_base_upf_opt.0000/make.out`，
而 A/B 实际编译的是 `--define upf` 今天的旗标集（标签 `upf_b`）。两者不同：

```
upf_opt : -prefetch-profile-trip-count=false
upf(今) : -prefetch-profile-trip-count=true
          -prefetch-capped-distance-needs-trip-count=false
          -prefetch-min-exposed-stall=4        ← 这条会砍掉一批插入点
```

所以 §22.2 说的"395 条 prfm、112 个放置点"**不是被测二进制的数字**。
被测的是 **253 条**。用 `dump.sh 502.gcc_r upf_b` 重放之后完全对上了：

```
candidate=28933  placed=94  rejected=28698
bin1 prfm = 253        ← 与 SPEC 编出来的 cpugcc_r_base.upf_b 逐条相同
```

**教训：普查是用来解释某一次 A/B 的，就必须复放那一次 A/B 的标签。**
SPEC 的 build 目录按标签分开（`build_base_upf_opt.0000`、`build_base_upf_b.0000` …），
拿手边最老的那个复放，得到的是另一个配置的画像。
这条加进交接文档 §9 的坑清单。

附带一个尚未对账的差：**94 个放置点对应 253 条 `prfm`**，比例 2.7。
一个放置点展开成多条 `prfm` 是可能的（切片克隆落在多个块里），
但这个比例没有验证过，和 §22.2 里 520 的"差 1"是同一类欠账。

### 22.5 把 4678 那个哑桶拆开：`Indirect@` 直方图

`reason=Distance@5282` 是全套最大的单一拒绝桶（502 上 4678/28933，
520 上 39/45，541 上 23/46，557 上 2/4，505 上 37/65），
而它只等于一句"`analyzeIndirectAccess()` 返回了 false"——那个函数有
**13 个**终止性失败出口，从"目标 load 根本不在循环里"到"找不到归纳变量"都有。
在这个数字上没法讨论"这道门是太松还是太紧"。

改动（spec：`docs/superpowers/specs/2026-09-18-indirect-refusal-attribution-design.md`）：
新增 `STATISTIC(NumSkippedIndirect)`，13 个出口各自 `PREFETCH_SKIP` 记下自己的
`__LINE__`，同时**删掉** `tryIndirectPlacement()` 第一行的那次 `PREFETCH_SKIP`
——槽位里存的是**最后一次**记录，外层不删就会把内层盖掉。
**没有任何候选的命运改变**，变的只是 dump 那行文字。

用改后的编译器重放 `upf_b`，4658 条原本同名的拒绝分成了七档：

| 行 | 拒绝的是什么 | 条数 | 占比 |
|---|---|---|---|
| 4941 | 一个 PHI，既不是归纳变量、也不是分支合流、也不是循环携带 | **3108** | 67% |
| 5230 | 压根没找到归纳变量 | **1245** | 27% |
| 4870 | 指针操作数不是 instruction | 115 | 2.5% |
| 5150 | 切片里有会写内存 / 可能抛 / 不保证返回的调用 | 100 | 2.1% |
| 5107 | load 的地址来自另一个 load，且没有对象可以承载它 | 65 | 1.4% |
| 5126 | 索引 load 与循环内某条 store must-alias | 23 | 0.5% |
| 5219 | 菱形的某条臂可能出错 | 2 | — |

读法：

- **94% 集中在两个出口，而且都是"归纳变量"这一个概念**（4941 + 5230）。
  §20 那份 spec 论证过 `:5230` 是任何步长表示法的放宽都够不着的
  ——它是"这个循环里没有 DFS 会去看的 PHI"。
  **如果这 1245 条真的都是结构性不可达，那 502 上 `analyzeIndirectAccess()`
  可动的空间只有 3108 条**，而不是 4658 条。这需要单独验证，本节不下结论。
- `:4941` 这一档正是 `-prefetch-nonconstant-indirect-step`（§20）碰的那扇门：
  `isLoopIV` 拒掉 PHI 之后，候选就落到这里。lit 里
  `indirect-nonconstant-step.ll` 的 OFF 侧现在报 `Indirect@4941`，
  **spec 里原先猜的是 `:5230`，猜错了，已更正**。
- 值得注意 `:5150`（调用会写内存）只有 100 条。"切片里有调用"不是 502 的瓶颈。

同一次普查顺带把全套拒绝原因刷新了一遍（**行号相对 §18–§21 整体下移约 22 行**，
因为这次改动往文件里加了 27 行；对照表：
`Safety@5579→5601`、`Safety@7257→7279`、`Safety@7248→7270`、
`Profit@5820→5842`、`Distance@5623→5645`）：

```
 9671 Safety@5601      5158 Safety@7279      4608 Safety@7270
 3108 Indirect@4941    1342 Profit@5842      1245 Indirect@5230
  928 Distance@5645     815 Safety@5606       743 Distance@2293
  356 Safety@4053       179 Safety@5422       115 Indirect@4870
  115 Distance@5515     100 Indirect@5150      69 Safety@5437
   65 Indirect@5107      33 Unrecorded@0       23 Indirect@5126
   10 ByteDistance@5389   8 Distance@5747       5 Safety@4273
    2 Indirect@5219
```

两件顺带看见的事：

- **`Safety@7270` 在 502 上是 4608 条**，这就是 §21.2 在 531 上定位到的
  `shouldPartialInline()` 递归检查（原 `:3158`）下游的那道 Layer 2 闸门。
  502 是目前唯一一个既有足够样本、又有可跑 A/B 的子项，
  所以"放宽递归检查"那个 spec 如果要做，验收子项应该是 502 而不是 531。
- **`Unrecorded@0` 有 33 条**：还有拒绝路径一个计数器都没记。数量很小，
  但说明 `PREFETCH_SKIP` 的覆盖仍有洞。

验收（spec 里写的四条）全部满足：

1. `indirect-nonconstant-step.ll` 改成断言 `reason=Indirect@` 之后，
   **对未打改动的编译器 FAIL**——这次是自然发生的：ninja 因为
   `llvm-lit` 不是一个 target 而整条命令失败、什么都没编，
   于是第一次 lit 跑的就是改前的 `opt`，两个文件都 FAIL，
   FileCheck 打出 `possible intended match ... reason=Distance@5282`。
2. 新增 `indirect-refusal-attribution.ll` 钉住第二个出口：
   `scan_call_writes` → `Indirect@5150`，`chase_no_iv` → `Indirect@4941`，
   两个不同的行。
3. `llvm/test/Transforms/UniversalDataPrefetch/` **99/99 PASS**。
4. 直方图见上。

### 22.6 这一节更新了什么

- **§21 结尾"541 值得一组 base vs upf"已执行，结论是无效应**；
  连带推翻"UPF 关掉 `LoopDataPrefetch` 是 541 的损失来源"这个担忧。
  "UPF 该不该和 `LoopDataPrefetch` 互斥"这个设计问题，在 541 上的答案是
  **无所谓**。
- **推翻"520 最 DRAM 受限所以值得测"**：520 一条都插不进去。
  memory 里"520 实为全套最 DRAM 受限（1.81%）"那条事实本身没错，
  错的是从它推出"值得测"。
- **新增一条测量规矩**：base 侧如果自带 `prfm`（即 `LoopDataPrefetch` 插了东西），
  必须给 base 侧加 `-Wl,-mllvm,-aarch64-enable-loop-data-prefetch=false`，
  否则量的是换手不是增量。本轮五个子项里只有 541 中招
  （502/500/520/505 的 base 侧本来就是 0 条）。
- **新增一条坑**：普查复放的标签必须和被解释的那组 A/B 的标签一致（§22.4）。
- **§18 的那句附注（`NumSkippedDistance` 名字是错的）已落实修复**，
  `analyzeIndirectAccess()` 现在用自己的计数器和 13 个行号。
- **欠账两笔**：520 的"0 placed 但 1 条 prfm"，502 的"94 个放置点 253 条 prfm"。
  在做"放置数 vs prfm 数"对账之前，这两个数都不能当作已核对。

## 23. 502 退化的归因换了一个：不是缺失份额，是 profile 权重的作用域（2026-09-19）

**这一节推翻的是我自己在 §22.3 末尾写下的归因方向**，以及
`universal-prefetcher-machine-handoff.md` §7 第 8 条里提的
`-prefetch-min-miss-share` 那个候选做法。**那道闸门会砍掉收益最大的子项。**

这是一次**只读普查**，没有跑任何 A/B，没有改任何代码。它的作用是在写 spec
之前先证伪一个设计方案；结果是方案被证伪了，同时露出了一个更干净的分界面。

### 23.1 口径：三个子项都用 A/B 实际用的标签复放

`bash upf_tools/scripts/dump.sh $B upf_b`，三个子项的复放都精确复现了当时
测量的那个二进制——这是 §22.4 那条坑（复放标签必须和 A/B 标签一致）第一次
被当作前置检查来用：

| 子项 | 候选数 | 放置数 | 复放 prfm | 被解释的 A/B 结论 |
|---|---|---|---|---|
| 505.mcf_r | 65 | 4 | 6 ✓ | **+2.09%** CI [+1.50,+2.68]，10/10 |
| 523.xalancbmk_r | 1730 | 63 | 111 ✓ | **+2.66%** CI [+2.01,+3.31]，10/10 |
| 502.gcc_r | 28933 | 94 | 253 ✓ | **−0.57%** CI [−0.91,−0.24]，9/10 |

（"放置数 vs prfm 数"的对账仍然欠着，见 §22.6；这里只用到"同一标签复放出
同样的 prfm 数"这个较弱的性质，它足以说明分布是从被测的那个二进制上取的。）

### 23.2 缺失份额（cachemiss）在这三个子项上分不开

放置点上的 `cachemiss`：

| 子项 | 中位 | 最小 | 最大 | A/B |
|---|---|---|---|---|
| 505.mcf_r | **0.2620** | 0.2620 | 0.3900 | 收益 |
| 523.xalancbmk_r | **0.0040** | 0.0000 | 0.6000 | **收益** |
| 502.gcc_r | **0.0125** | 0.0000 | 1.0000 | 退化 |

**523 是全套收益最大的子项，而它放置点的缺失率比退化的 502 还低一个数量级。**
任何一道能把 502 滤干净的 miss-share 阈值（0.15 一带）都会砍掉 523 的 63 条里
的 60 条。这跟 §17.3 已经确认的事实是一致的：523 根本不是内存受限的子项，
它的收益不可能来自"把 DRAM 缺失挡掉"。所以
**`-prefetch-min-miss-share` 这个方案作废，不要再提。**

一并说明为什么 §22.3 会指错方向：那一节只看了 502 一个子项的放置点，
看到 `dram=0.000`、`cachemiss` 中位 0.013，就推出"这些 load 不该被预取"。
这个推理的缺陷是**没有对照**——收益子项的放置点长什么样，当时没看。

### 23.3 profile 权重分得开，而且有个悬崖

同样三组放置点，按 profile `count`：

| 子项 | p25 | 中位 | p75 | 最大 | 放置点 count 之和 | 全子项候选权重之和 | **覆盖份额** | **放置点在本子项候选分布里的中位百分位** |
|---|---|---|---|---|---|---|---|---|
| 505.mcf_r | 11923 | 47230 | 127817 | 154679 | 249293 | 3325168 | **7.497%** | **81.5%** |
| 523.xalancbmk_r | 83 | 234558 | 234558 | 669412 | 9302964 | 195991108 | **4.747%** | **76.0%** |
| 502.gcc_r | 21 | **127** | 416 | **1459** | 19919 | 18829330 | **0.106%** | **36.8%** |

最后一列是关键：**502 预取的是它自己候选列表里偏冷的那一半**，中位放置点
比 63% 的候选都要冷。两个收益子项则都在 75% 分位以上。

按 `count` 设阈值，存活的放置点数：

| `count ≥` | 505 | 523 | 502 |
|---|---|---|---|
| 0 | 4/4 | 63/63 | 94/94 |
| 50 | 4/4 | 52/63 | 58/94 |
| 100 | 4/4 | 47/63 | 49/94 |
| 200 | 3/4 | 41/63 | 34/94 |
| 300 | 3/4 | 41/63 | 26/94 |
| 500 | 3/4 | 37/63 | 22/94 |
| **1000** | **3/4** | **36/63** | **1/94** |
| 5000 | 3/4 | 33/63 | 0/94 |

502 在 500→1000 之间整体塌掉（22→1，它的最大值才 1459），而两个收益子项
在 5000 处还剩 3/4 和 33/63。**这是三个子项之间唯一一条位置一致的分界线。**

（523 的中位和 p75 同为 234558，说明它一半以上的放置点共享同一个 count 值——
同一个热函数的多个放置点。这不影响上面的结论，但意味着 523 的"36/63"里
成分不如数字看起来那么多样。）

### 23.4 根因：排名和截断都是逐函数的

`run()`（`UniversalDataPrefetch.cpp:7241`）**逐函数**执行，
`identifyCandidates()`（`:2716`）因此也是逐函数的：`:2886` 按
`Count × AvgLatency` 降序 `stable_sort`，`:2899–2903` 用
`-prefetch-top-n`（默认 400）截断。两步都只在一个函数内部生效。

502 有 28933 个候选散在几百个函数里，**top-n 从来不会绑住任何一个函数**——
而一个冷函数里排第一的 load 仍然是冷的。`isDelinquentLoad()`（`:935`）的
四道闸门（`P.Count` 非零、`PrefetchMinProfileCount`、`isTranslationBound()`、
`effectiveSlowLatency`、`exposedStall`）**没有任何一处要求这条 load 在全程序
尺度上有份量**。

这是 §7 第 6 条早就记下的"`isProfitable()` 里 `Count` 两边约掉"在**放置结果上
第一次被观测到的后果**：收益和成本都正比于 `Count`，约掉之后，一条一轮执行
21 次的 load 和一条执行 23 万次的 load 在成本模型眼里同样值得预取。此前这条
只被描述为"不知道循环有多热"，现在知道它具体造成了什么。

### 23.5 一个必须先说清的前提：这个旋钮已经存在，而且已经测过一次

`-prefetch-min-profile-count`（`:572–575`，`cl::init(0)`，**默认关**）已经接进
SPEC config 的 `%{mincount}`。§15.3 在 502 上按 **mincount=5** 跑过 n=10：
**−0.53%，CI [−1.30%, +0.24%]，5/10，无效应**；本文件 :1858 还记了一句
"在真实 profile 上一个都没有在过滤"。

上面的表说明了它当时滤掉了什么：**阈值 5 在今天这组旗标下只拿掉 94 个放置点里的
5 个**（`count<5`；`count<10` 是 12 个），在 §15.3 当时那个构建上是 494 里的 114 个
（23%）——两次都只动到分布最冷的那个尾巴，而 502 放置点 count 的 p25 是 21、
中位 127、最大 1459。阈值 1000 拿掉的是 94 里的 **93**。

所以 §15.3 那个负结果**不覆盖**当前这个假设：它证明的是"把最冷的一个尾巴剪掉
不改变运行时间"，不是"权重闸门无效"。两者之间隔着两个数量级和 23.3 那道悬崖。
这一点必须写在前面，否则就是拿一个已经否掉的旋钮再排一次队。

（同样要留意 :1858 那条：`-prefetch-min-latency=15` 和
`-prefetch-min-exposed-stall=4` 在真实 profile 上根本不在起作用的位置上。
本节提的是第三道闸门，不要把它和那两道混起来读。）

### 23.6 还没做的，和为什么

**没有跑 A/B。** 下一步本来是 `--define mincount=1000` 的 n=10 + 零差异对照
（零代码改动、零重建，约 2.5–3 小时），用来证伪"砍掉冷放置点能把 0.57% 拿回来"。
按用户 2026-09-19 的指示，这一节先只做记录，A/B 押后。

**绝对条数不是最终形态。** 采样数在子项之间不可移植（放置点 count 中位数
505=47230 / 523=234558 / 502=127，差三个数量级）。如果 A/B 证实了机理，
落地形式应该是**占 profile 总权重的份额**，或者把排名/截断做成全程序的——
后者在 ThinLTO 下每个模块只看到一个分片，全程序视图只能从 profile 文件本身取
（profile 是全程序的，模块不是），改动大得多，应该等 (i) 给出证据之后再考虑。

### 23.7 这一节更新了什么

- **推翻 §22.3 的归因方向**（"`isDelinquentLoad()` 只看延迟不看缺失份额"）
  和 handoff §7 第 8 条里的 `-prefetch-min-miss-share` 方案。作废原因不是
  "没效果"，是**会砍掉收益最大的子项**。
- **§15.3 的 mincount 负结果需要限定读**：它证明的是"阈值 5 无效应"，
  不是"权重闸门无效应"，因为阈值 5 在 502 上滤掉零条。
- **§7 第 6 条第三项（`Count` 两边约掉）从"理论缺陷"升级为"已观测到后果"**，
  后果就是 23.3 那张表最后一列。
- **新增一条方法论**：判断一个闸门之前，必须同时看**收益子项和退化子项**的
  放置点分布。只看退化子项会得出反向的设计（§23.2 就是这么错的）。

---

> **§24–§27 是预留号段**，留给四次已经跑完但还欠写的 A/B：`mincount=1000`
> （`upf_mc0`/`upf_mc1k`，09-19 02:45）、同二进制零差异对照
> （`upf_ctla`/`upf_ctlb`，09-19 04:19）、份额闸门（`upf_sh0`/`upf_sh1`，
> 09-19 18:16）、以及 upf on/off（`upf_off`/`upf_on`，09-19 23:22）。
> 原始日志都在 `upf_tools/results/`。这里先把号占住，是因为
> `docs/superpowers/specs/2026-09-20-*.md` 两份 spec 已经按"§28"引用了下面这一节，
> 改号会把引用打断。**这个空档是有意的，不是丢了四节。**

## 28. 给跨函数路径补归因：一次证明自己什么都没改的普查（2026-09-20）

### 28.1 问的是什么

`-prefetch-verbose-dump` 的 `reason=<Counter>@<line>` 自 §18 起能说出是哪道闸门
拒的候选，但**跨函数那条路上说不出**。`analyzeCalleeSlice()` 有十四个终止出口、
`shouldPartialInline()` 有三个，而这十七个出口全部被两个调用者的四行
（`run():7388/7397`、`findPlacement():5710/5715`）盖成同一个 `Safety@`。原因是
`PREFETCH_SKIP` 写的是 `LastSkipCounter`/`LastSkipLine` 一个槽位，**槽里留的是
最后一次 skip**，所以调用者在被调分析失败之后再盖一次章，就把被调自己的行号
抹掉了——和 §18 在 `analyzeIndirectAccess` 上遇到的是同一个机制。

在 502.gcc_r 上这四行盖住了 28933 个候选里的 **20297** 个，七成，而报出来的行号
只说明"是哪个调用者注意到的"。

**单一变量**：十七个出口各自盖章（新计数器 `Slice` / `Inline`），四个调用者侧的
章撤掉。行为一行没改。

### 28.2 口径

`bash upf_tools/scripts/dump.sh $B upf_b` 复放九个子项的归档链接命令，两个标签：
`head`（HEAD 的编译器）和 `attr`（打了归因改造的编译器）。
产物在 `/tmp/upfdump/census/{head,attr}/`。同一份链接命令、同一份 profile、
同一组旗标，只有编译器不同。

### 28.3 放置数一条没动

| 子项 | 候选 | 拒绝 | 放置 head | 放置 attr |
|---|---|---|---|---|
| 500.perlbench_r | 4297 | 4280 | 17 | 17 |
| 502.gcc_r | 28933 | 28566 | 367 | 367 |
| 505.mcf_r | 65 | 61 | 4 | 4 |
| 520.omnetpp_r | 46 | 45 | 1 | 1 |
| 523.xalancbmk_r | 566 | 547 | 19 | 19 |
| 525.x264_r | 1420 | 1371 | 49 | 49 |
| 531.deepsjeng_r | 219 | 219 | 0 | 0 |
| 541.leela_r | 46 | 45 | 1 | 1 |
| 557.xz_r | 4 | 2 | 2 | 2 |

九个子项逐项相等。这是这次改造唯一需要成立的性质。

### 28.4 `Safety` 桶裂成了三块，而且分毫不差

| 子项 | head `Safety` | attr `Safety` | + `Slice` | + `Inline` | 核对 |
|---|---|---|---|---|---|
| 500.perlbench_r | 3591 | 24 | 2706 | 861 | 24+2706+861=3591 ✓ |
| 502.gcc_r | 21174 | 877 | 14874 | 5423 | 877+14874+5423=21174 ✓ |
| 505.mcf_r | 22 | 3 | 17 | 2 | ✓ |
| 523.xalancbmk_r | 14 | 14 | — | — | ✓（没有跨函数候选） |
| 525.x264_r | 325 | 2 | 323 | 0 | ✓ |
| 531.deepsjeng_r | 196 | 0 | 16 | 180 | ✓ |
| 541.leela_r | 20 | 0 | 6 | 14 | ✓ |
| 520 / 557 | 0 | 0 | — | — | ✓ |

全套合计 `Slice` **17942**、`Inline` **6480**，和 `Safety` 的减少量
（25342 → 920）完全相等。其余七个计数器（`Indirect`/`Profit`/`Distance`/
`ByteDistance`/`Budget`/`Unrecorded`）逐子项一字未变。

### 28.5 两件此前看不见的事

**一、`Inline@` 全部是同一行。** 九个子项、6480 次拒绝，行号直方图只有一个键：

```
500.perlbench_r  {3300: 861}
502.gcc_r        {3300: 5423}
505.mcf_r        {3300: 2}
531.deepsjeng_r  {3300: 180}
541.leela_r      {3300: 14}
```

`:3300` 是"被调函数体内任何地方调用了自己"这道全身扫描。
`shouldPartialInline()` 另外两个出口（声明/空函数、可变参数）**在整套 SPEC 上
一次都没有触发过**。也就是说"部分内联不可行"这个类别在实测上等于一条具体的
启发式，这直接催生了 §29 的改动。

**二、`Slice@` 里最大的一块不是调用也不是别名，是一个 PHI。**

| 行 | 含义 | 500 | 502 | 505 | 525 | 531 | 541 |
|---|---|---|---|---|---|---|---|
| 3465 | 指针操作数不是指令 | 113 | 956 | 3 | 206 | 6 | 1 |
| 3504 | 切片里有副作用调用 | 213 | 1887 | — | 2 | — | 5 |
| 3541 | 读栈槽但没有可达的存储 | 4 | 562 | — | — | 10 | — |
| 3555 | 切片里有 alloca | 5 | 872 | — | 16 | — | — |
| **3585** | **PHI 由被调侧的循环携带，而那不是探针循环** | **1988** | **6615** | 8 | 8 | — | — |
| 3752 | 二级 load | — | 175 | — | 11 | — | — |
| 3812 | load 不后支配 entry | — | 496 | — | — | — | — |
| 3900 | 地址取自一个可能被写改写的值 | 383 | 3311 | 6 | 80 | — | — |

`3585` 两个子项合计 **8603**，是补完归因之后整套里最大的单点拒绝，
也是下一个该看的目标。

### 28.6 结论与欠账

- 归因改造是纯 no-op，九个子项放置数逐项相等，`Safety` 的减少量和新增两个
  计数器之和分毫不差。可以按"不改行为"来提交。
- 一个占 70% 的哑桶换成了十七个可定位的出口，并立刻给出两条可执行线索：
  `Inline@` 收敛到一条全身递归扫描（§29 处理），`Slice@3585` 的 8603 次拒绝
  （尚未处理）。
- **`Unrecorded@0` 仍然没有解释**（500 有 9 次、502 有 43 次、525 有 4 次），
  它表示有出口在没有盖章的路径上返回。这次改造没有碰它，数值也没变。
- 各子项的理论上限（`potential.py`，只读，只看 profile）一并记在这里，
  §29 要用到 531 那一行：

| 子项 | 采样 load 周期里属于慢尾的份额 | `isDelinquentLoad()` 看得到的份额 |
|---|---|---|
| 523.xalancbmk_r | 78.11% | 99.43% |
| 520.omnetpp_r | 62.83% | 91.11% |
| 505.mcf_r | 60.79% | 96.69% |
| 525.x264_r | 30.60% | 88.10% |
| 502.gcc_r | 29.83% | 88.82% |
| **531.deepsjeng_r** | **16.46%** | 62.12% |
| 500.perlbench_r | 12.31% | 82.36% |
| 541.leela_r | 9.05% | 72.82% |
| 557.xz_r | 7.47% | 56.08% |

## 29. 把递归扫描收窄到地址切片：普查先行，A/B 作废（2026-09-20）

### 29.1 问的是什么

§28.5 把 `shouldPartialInline()` 的实测行为收敛成了一行：
`UniversalDataPrefetch.cpp:3300` 的"被调函数体内任何地方调用了自己就拒绝"。
被克隆进调用者的是**地址切片**，不是函数体；切片够不着的自调用和被克隆的东西
没有关系，而切片够得着的自调用，`analyzeCalleeSlice()` 自己的调用检查
（`mayReadOrWriteMemory() || !doesNotThrow() || !willReturn() || hasOperandBundles()`）
无论这个选项开关都会拒——一个持有 delinquent load 的被调，按定义就是会读内存的
被调。所以全身扫描不是对克隆的保守，而是对它的一个**代用品**，而且不精确。

**单一变量**：`-prefetch-partial-inline-recursive`（默认 `false`，即保持全身扫描）。

### 29.2 普查：五个子项放置数上升，零个下降

标签 `rec1` = `attr` 的编译器 + `-prefetch-partial-inline-recursive=true`，
同一份 `dump.sh` 复放。

| 子项 | 候选 | 放置 attr | 放置 rec1 | 差 |
|---|---|---|---|---|
| 500.perlbench_r | 4297 | 17 | **30** | +13 |
| 502.gcc_r | 28933 | 367 | **425** | +58 |
| 505.mcf_r | 65 | 4 | **5** | +1 |
| 520.omnetpp_r | 46 | 1 | 1 | 0 |
| 523.xalancbmk_r | 566 | 19 | 19 | 0 |
| 525.x264_r | 1420 | 49 | 49 | 0 |
| 531.deepsjeng_r | 219 | 0 | **4** | +4 |
| 541.leela_r | 46 | 1 | **2** | +1 |
| 557.xz_r | 4 | 2 | 2 | 0 |

没有一个子项变少。四个不动的子项（520/523/525/557）连 `Slice@` 直方图都逐行
相同，它们的二进制应该是同样的字节——用 `sha256sum` 核对比跑一遍便宜。

### 29.3 6480 次拒绝去了哪里

`Inline@` 在 `rec1` 里**归零**，整批重新分流到 `Slice@` 的各个出口和放置。
531 是最干净的一例，它原来的 180 全在这一条上：

| 行 | 含义 | attr | rec1 | 净增 |
|---|---|---|---|---|
| 3465 | 指针操作数不是指令 | 6 | 32 | +26 |
| 3541 | 读栈槽但没有可达的存储 | 10 | 65 | +55 |
| 3555 | 切片里有 alloca | 0 | 50 | +50 |
| 3585 | PHI 由被调侧的循环携带 | 0 | 45 | +45 |
| placed | | 0 | 4 | +4 |

26+55+50+45+4 = **180**，一条不多一条不少。500 的 861 和 502 的 5423 同样
逐项配平（500：`Slice` 2706→3321、`Profit` 314→469、`Distance` 186→261；
502：`Slice` 14874→19072、`Profit` 1620→2488、`Distance` 1042→1264）——
后面这两个计数器涨，说明有候选**穿过了**切片分析，走到了收益模型才被拒，
这正是把代用品换成真检查该有的形状。

### 29.4 531 的四条预取：进了二进制，但不该指望它变快

`llvm-objdump -d` 在 531 的 `rec1` 二进制里能找到四条 `prfm`，形状是
`prfm pldl1keep, [x21, #0x1e0]`——基址加常量偏移，没有调用，正是克隆切片该有的
样子（Release 构建不 dump 切片，所以这一步只能反汇编来确认）。

但 dump 里这四条指向的是**同一条源码 load**，`search.cpp:594`：

```
count=3444 avg=9 max=203 src=L1:0.994/... cachemiss=0.000 dist=1
```

`L1` 命中率 0.994、`cachemiss=0.000`、平均延迟 9 周期、提前量算出来是 1 —— 
**这条 load 根本不缺失**，它能进来是因为 `max=203` 把 `slowlat` 抬到了 172.8。
所以 531 上不应该预期收益；这次改动在 531 上要证明的是"闸门开对了"，
不是"531 变快了"。它同时是 §23.4 那条"`isProfitable()` 里 `Count` 两边约掉、
没有任何一处要求这条 load 在全程序尺度上有份量"的又一个直接证据，
也是后面那道统一 stall 份额门限要处理的第一个对象。

另外，四条里有三条是 `_Z6searchP7state_tiiiii` 同一个基本块里**字节相同**的
指令（`iter=1535/1537/1539`，同一个 `hdr@1059:d1`）。
`generatePartialInlinePrefetch()` 没有做块内去重，这是一条独立的欠账。

### 29.5 A/B 作废：502 侧段错误，而计分把崩溃算成了收益

普查只说"插了更多预取且一条没丢"，不说时间。验收标准是
**没有任何子项退化**，不是收益多大。

跑的是普查里动了的五个子项，每个两组换位：

```bash
bash upf_tools/scripts/pair_knob.sh $B 10 \
     rec0 "--define recinline=false" rec1 "--define recinline=true"   # 组 1
bash upf_tools/scripts/pair_knob.sh $B 10 \
     rec1 "--define recinline=true" rec0 "--define recinline=false"   # 组 2
python3 upf_tools/scripts/swap_merge.py upf_tools/results/recinline.$N.log rec0 rec1
```

驱动脚本 `upf_tools/scripts/run_queue_recinline.sh`，顺序
502 → 500 → 531 → 541 → 505，`REPS=10`，日志
`upf_tools/results/recinline.{502,500,531,541,505}.log`。
`rec0` 是参考侧，所以正数表示开选项更快。

前置检查（已做，两侧确实是不同的二进制，避免 §22.4/machine-handoff 那个
"和自己比"的坑）：

| 标签 | sha256（前 12） | 链接进二进制的 `prfm` |
|---|---|---|
| `upf_rec0` | `29fda36aa716` | 253 |
| `upf_rec1` | `1b730f42455b` | 297 |

+44 条，普查侧是 +58 个放置点——差额是落在 ThinLTO 导入定义里、没进最终二进制
的那部分，和 §22.6 欠的那笔"放置数 vs prfm 数"对账是同一笔账。

#### 这一轮没有产出任何时间数据

`upf_tools/results/recinline.502.log` 的原始轮次：

```
# warm-up (discarded): rec0=225 rec1=3.28
round 1  rec0=225  rec1=3.50      round 6   rec0=225  rec1=3.32
round 2  rec0=225  rec1=3.30      round 7   rec0=225  rec1=3.26
round 3  rec0=226  rec1=3.27      round 8   rec0=225  rec1=3.27
round 4  rec0=225  rec1=3.28      round 9   rec0=226  rec1=3.27
round 5  rec0=225  rec1=3.28      round 10  rec0=226  rec1=3.28
== 502.gcc_r  rec0_median=225  rec1_median=3.28
   配对: +98.67% (正=rec1 更快)  95%CI [+98.50%, +98.83%]  0/10 轮 rec1 更慢
```

**`rec1` 那一侧是崩溃，不是快。** 3.28 s 是段错误退出的时间。队列在第二组
第 2 轮被中止（`TaskStop`，`pgrep -c specperl` 随后为 0），500/531/541/505
四个子项一轮都没跑，本节没有可用的时间结论。

崩溃点用 `gdb -batch -ex run -ex bt` 定位，在 `rtlanal.c:2110`：

```
volatile_refs_p+188:  add   x8, x21, x8, lsl #3
volatile_refs_p+192:  ldur  x8, [x8, #-8]        ; XEXP(x, i+D)，i+D 已钳位
volatile_refs_p+196:  ldrh  w8, [x8]             ; GET_CODE(那个值) —— SIGSEGV
volatile_refs_p+200:  prfm  pldl1keep, [x19, x8]
```

调用栈 `cse_main → df_analyze → fast_dce → prescan_insns_for_dce →
deletable_insn_p → volatile_refs_p → volatile_refs_p`。故障的不是 `prfm`
（`prfm` 对任何地址都不会故障），是**为了算出预取地址而提前两条发出的普通
load**。根因、修法和验证见 §30；这个选项**不是**根因，它只是让一个从任何
"实参由调用者从内存读出"的 Layer 2 候选都能触发的缺陷现了形。

#### 两条方法上的账

1. **`ignore_errors = 1` 会把崩溃计分。** SPEC 配置里这一项让链接失败仍然
   退出 0（§22 的坑），这次进一步暴露出**运行**失败也照样进计时。
   `pair_knob.sh` 的 `built()` 只检查可执行文件存不存在，分不出"跑得快"和
   "跑崩了"。修法见 §30.6。
2. **一侧比另一侧快 68 倍时，不要先去解释它。** 这一条 +98.67%、CI 半宽
   0.17%、10/10 轮同号的结果在统计上完美，而它描述的是一个不存在的效应。
   统计量越干净越要先问"这两侧跑的是同一个工作量吗"。

A/B 必须从头重跑，前提是先把崩溃检测加进 `pair_knob.sh`。

## 30. 用非故障载入读掉那条会 SIGSEGV 的切片 load（2026-09-20）

### 30.1 问的是什么

§29.5 的段错误。`analyzeCalleeSlice()` 拒绝地址切片里的二级间接，并在
`UniversalDataPrefetch.cpp:3717` 的注释里写明了放过一级的理由：

> The advance is clamped to the loop bound, so the load stays inside its own
> array and the value is merely the wrong one.

这半句只在**调用者用算术从归纳变量算出实参**时成立（`gep arr, i`、
`hash[i] & mask`）。`volatile_refs_p` 传的是 `XEXP(x, i)`——**从内存读出来的**。
钳位 `i` 限定的是读哪个槽，不是槽里装的是什么，而 `rtunion` 的一个槽装整数和
装 `rtx` 一样常见。于是被调的第一条 load 相对于**实际发射的代码**已经是二级
解引用，而相对于**唯一检查它的分析**还是一级：

- `cloneCallerChain()`（`:4081`）管自己这一层，拒绝二级 load，但它放行的一级
  load 结果是"投机的"这件事随函数返回而消失；
- `analyzeCalleeSlice()` 以 `Advanced = {IVArg}`、`Speculative = {}` 重新起头，
  于是被调那条 load 是 `FromAdvanced` 而不是 `FromSpeculative`，被放行。

**单一变量**：`callerArgIsLoaded()` 判定 + 把 `FromSpeculative` 的 load 从
"拒绝"改成"降级为 SVE `ldnf1`"。两侧编译器只差这一个改动
（`3671a4b2329a`，参照侧是 `26d088910e05` 对应的 `census/attr` 普查）。

### 30.2 lit：先证明不打补丁会 FAIL

`llvm/test/Transforms/UniversalDataPrefetch/callee-slice-speculative-arg.ll`。
调用者循环读出它要传的实参（`probe(arr[i])`），被调以一条对该指针的 load 开头。
**不打补丁时两条 RUN 都 FAIL**，默认那条克隆出的正是 502 的形状：

```llvm
%e.pref    = load ptr, ptr %g.pref, align 8    ; caller 链，下标已钳位
%code.pref = load i64, ptr %e.pref, align 8    ; ← 会 SIGSEGV 的那条
%ga.pref   = getelementptr [0 x i64], ptr @tab, i64 0, i64 %code.pref
call void @llvm.prefetch.p0(ptr %ga.pref, i32 0, i32 0, i32 1)
```

打补丁后 PASS，第二条 load 变成 `setffr` / `ptrue.nxv2i1` / `ldnf1.nxv2i64` /
`extractelement`；`-prefetch-use-non-faulting-loads=false` 那条则一条 prefetch
都不发（候选整体放弃），把回退路径也钉住。全量 104 个测试通过。

### 30.3 端到端：崩溃消失，输出逐字节相同

同一条命令行（`gcc-pp.c -O3 -finline-limit=0 -fif-conversion -fif-conversion2`），
都在 `run_base_refrate_upf_rec1.0000` 下、都开 `-prefetch-partial-inline-recursive`：

| | 修前二进制 | 修后二进制 |
|---|---|---|
| `gdb -batch -ex run -ex bt` | **SIGSEGV**，栈同 §29.5 | **exited normally**，退出码 0 |
| 输出 `.s` | 截断 | 13433194 字节，与默认（`rec0`）二进制的输出**逐字节相同** |
| 二进制里 `ldnf1`/`setffr` | 72 | 124 |
| 放置数 | 425 | 416（−9） |

`rtlanal.c:2110` 那个候选现在不是被静默降级，而是降级之后在 `Profit@6054`
被成本模型否掉——`ldnf1` 序列要计价。逐字节相同的输出是这条路径**语义无损**
的最强证据：走的是同一段代码，只是额外发了一批不会故障的读。

### 30.4 默认路径的代价：九个子项一共 −2

`census_all.sh nfspec`，对照 `census/attr`（§28 的那一份），默认开关，
单一变量就是本节这个改动：

| 子项 | 候选 | attr | nfspec | 差 |
|---|---|---|---|---|
| 500.perlbench_r | 4297 | 17 | 17 | 0 |
| **502.gcc_r** | 28933 | **367** | **365** | **−2** |
| 505.mcf_r | 65 | 4 | 4 | 0 |
| 520.omnetpp_r | 46 | 1 | 1 | 0 |
| 523.xalancbmk_r | 566 | 19 | 19 | 0 |
| 525.x264_r | 1420 | 49 | 49 | 0 |
| 531.deepsjeng_r | 219 | 0 | 0 | 0 |
| 541.leela_r | 46 | 1 | 1 | 0 |
| 557.xz_r | 4 | 2 | 2 | 0 |
| **合计** | | **460** | **458** | **−2** |

把改动引入的行号位移对齐（`:3450` 以下 +33，`:3715` 以上 +62）之后，这 −2
的来龙去脉可以逐条对上账：

| 计数点（按新行号） | 含义 | 502 attr → nfspec | 525 attr → nfspec |
|---|---|---|---|
| `Slice@3814` | 二级 load，旧的一刀拒绝 | 175 → **0** | 11 → **0** |
| `Slice@3807` | 投机 load 但没有非故障形式，仍拒绝（新增） | 0 → **46** | 0 → 0 |
| `Slice@3874` | 后支配检查 | 496 → 486 | 0 → 0 |
| `Slice@3962` | **写窗口**检查 | 3311 → **3450（+139）** | 80 → **91（+11）** |
| `Profit@6054` | 收益模型 | 1620 → **1622（+2）** | 847 → 847 |

502 上原来在二级 load 那一刀被拒的 175 个候选，46 个因为没有非故障形式仍然被拒
（`i16`/`i32`/`i64` 之外的宽度、或者所在函数已经用掉了 FFR），129 个被降级放行；
这 129 个加上后支配处少拒的 10 个，**139 个全部死在紧接着的写窗口检查上**。
525 的 11 个同样全部被降级、随后全部死在写窗口，放置数一个没动。真正的净损失
只有 `Profit` 多拒的 2 个。

**结论**：默认路径上这次改动实质是空操作（−2/460，且只在一个子项上），
而在递归选项那条路上它消掉了段错误、多出 52 条非故障载入序列。

### 30.5 这一节暴露的两笔欠账

1. **写窗口检查现在是跨函数路径最大的一道单点闸门。** 139/140 个被救出来的
   候选死在 `UniversalDataPrefetch.cpp:3962` 一带，而它和后支配、二级 load 是
   同一类问题（克隆读到了被调本不会读的东西），却仍然是"拒绝"而不是"降级"。
   §29.3 里 502 的 `Slice@3962` 本来就有 3311，现在 3450。这是
   "怎么让大家都有优化"最直接的下一块。
2. **`Profit@6054` 把 `volatile_refs_p` 否掉，正好是统一门限问题的实证。**
   成本模型按指令条数记固定常数，`ldnf1` 序列一进来就把一个
   `L1:0.998`、`cachemiss=0.000` 的候选压到线下。和 §29.4 的 531、§23.4 的
   逐函数排名是同一件事：该换成按停顿份额算的门限，而不是再加子项专用常数。

### 30.6 把崩溃检测加进测量脚本

`built()` 只检查可执行文件在不在，它看不见"文件在、但一跑就段错误"。
`pair_knob.sh` 现在加了两道**互相独立**的检查，因为崩溃只是"一轮提前结束"
的其中一种：

1. **`ran_clean()`** —— 读 SPEC 自己的记录。`specinvoke` 在
   `run_base_refrate_upf_<tag>.NNNN/speccmds.stdout` 末尾写
   `error: 1 children finished with errors`，然后照样 `specinvoke exit: rc=0`。
   那一行在、就判这一轮作废。对 09-20 那批目录回放验证过：`rec1` 被判崩溃，
   `rec0` 和 `opt` 判干净。
2. **`check()` 的半程门限** —— 预热的两侧取**较慢**的一个当参考（这样即使有
   一侧是坏的，门限也由好的那侧定），任何一轮低于参考的一半就中止整组。
   一个旋钮不会让程序快一倍。同一个函数顺带把 `NORESULT` 这种字符串也拦下
   —— 它原本会被后面的 `awk` 当成 0 参与统计。
   回放验证：`225`/`226`/`120` 放行，`3.28`/`112`/`CRASHED`/`NORESULT`/空串中止。

`run_queue_recinline.sh` 跟着改成：某个子项的第 1 组中止时跳过它的第 2 组
（两组跑的是同一对二进制，一侧坏了换位也坏），但继续跑后面的子项，
最后汇总中止的子项并以非零码退出。

作废的那份日志保留为 `upf_tools/results/recinline.502.void-crash.log`，
不要当成结果读。

### 30.7 这一节更新了什么

- 推翻 `UniversalDataPrefetch.cpp:3717` 原注释里"advance 被钳位所以 load 留在
  自己数组里"这半句（只在调用者用算术算实参时成立）。
- 给 §29.5 的 A/B 结论定性为**作废**，并说明必须重跑。
- 设计文档 §5.2 的 `-prefetch-use-non-faulting-loads` 与
  `-prefetch-partial-inline-recursive` 两条、以及 §3 里第二级间接检查的描述，
  已随本节同步。
- 提交：`d2e390816070`（spec + plan）、`3671a4b2329a`（改动 + lit 测试）。
- 测量脚本 `pair_knob.sh` 和 `run_queue_recinline.sh` 加了崩溃检测（§30.6）。
  这两个文件在 SPEC 树里、不进版本控制，所以换机器要按 §30.6 重做一遍。


## 31. 递归内联 A/B 重跑：两处退化、一处改善，以及把三者分开的那个数（2026-09-21）

### 31.1 问的是什么

`-prefetch-partial-inline-recursive`（以下 `rec1` = 开，`rec0` = 关）值不值得
打开。§29.5 那次 A/B 因为 502 侧段错误被计成收益而作废（§30 修掉了崩溃），
这是修完之后的重跑，也是这个选项第一次拿到可用的数字。

单一变量是这一个 `--define`；编译器在整条队列期间没有重建
（`build_relase/bin/clang-20`，09-20 05:14，HEAD `bac99dba29f0`）。

```
REPS=10 bash upf_tools/scripts/run_queue_recinline.sh
```

每子项两组换位、各 10 轮 ABBA、`taskset -c 383`，日志
`upf_tools/results/recinline.{502,500,531,541,505}.log`。
2026-09-20 07:26 起、09-21 03:32 止，约 20 小时，五个子项全部走完，
没有一组触发 §30.6 的崩溃闸门。

先确认两侧确实是不同的二进制，且差异就是这个选项该产生的：

| 子项 | rec0 prfm | rec1 prfm | Δ |
|---|---|---|---|
| 502.gcc_r | 253 | 293 | +40 |
| 500.perlbench_r | 17 | 29 | +12 |
| 531.deepsjeng_r | 0 | 4 | +4 |
| 541.leela_r | 7 | 8 | +1 |
| 505.mcf_r | 6 | 7 | +1 |

### 31.2 结果

`swap_merge.py` 合并两组，效应 = (d1+d2)/2、槽位偏置 = (d1−d2)/2。
符号检验按 n=20 的配对差算（每组 10 轮，两组合并）。

| 子项 | 配对中位差 | 占比 | 均值效应 | 95%CI | rec1 慢/快/平 | 符号 p | 槽位偏置 | 判定 |
|---|---|---|---|---|---|---|---|---|
| 502.gcc_r | −2.00 s | **−0.88%** | −0.93% | [−1.06, −0.79] | **20/0/0** | <0.0001 | +0.00% | **退化** |
| 541.leela_r | −2.00 s | **−0.53%** | −1.00% | [−1.75, −0.25] | 17/3/0 | 0.0026 | −0.07% | **退化** |
| 500.perlbench_r | +2.00 s | **+0.54%** | +0.53% | [+0.33, +0.72] | 2/17/1 | 0.0007 | +0.01% | ~~改善~~ 不可归因,见 §31.8 |
| 531.deepsjeng_r | 0.00 s | 0.00% | −0.02% | [−0.18, +0.14] | 2/3/15 | 1.0 | −0.02% | 无效应 |
| 505.mcf_r | −0.50 s | −0.14% | −0.01% | [−0.37, +0.35] | 10/8/2 | 0.81 | −0.34% | 无效应 |

541 的均值 −1.00% 被 rec1 侧三个长尾（386/381/398 s）拉大；中位 −0.53% 是
诚实数字，正文按中位引用。

**结论:验收不通过。** 验收标准是"没有退化子项",实得两退化、一改善、
两无效应。`-prefetch-partial-inline-recursive` 保持默认关闭。

**2026-09-22 补:那"一改善"作废。** §31.8 的布局对照证明 500.perlbench_r
在这套测法下的布局带宽有 1.4%,而本表 500 那一行是 +0.54%。它的 17/20
符号一致并不是"效应稳定",而是"一个固定的布局差被反复测到"——同一对
padding 种子的两组也读出 1/10 和 10/10 这种极端值。判定不变,因为判定
本来就是退化侧定的:502 的 −0.88% 和 541 的 −0.53% 没有被推翻(它们的
布局敏感度未测,502 的对照在 §31.10),而验收标准是"无劣化子项",所以
即使那一处改善是真的也不足以放行。

底噪口径要讲清楚：§11.9 那个"绑核 2.8%"是**同一份二进制五次运行的极差**，
不是配对设计的不确定度；换位配对该比的是零差异对照，523 单组读 +0.56%、
502 单组读 +0.04%（§11.8）。按极差口径这五个结论全都不成立，按配对口径
502 的 20/20 和 541 的 17/20 都远越过对照。判定不依赖这个分歧：两种读法下
都没有任何子项拿到稳定收益，而退化的符号在换位后一致。

槽位偏置这批都很小（最大 505 的 −0.34%），502 两组均值完全相同
（−2.10 s 对 −2.10 s）。

**推翻 §29.5**：那里记的 "+98.67%（rec1 更快）" 真值是 **−0.88%**，方向相反。
§29.5 作为"崩溃被计成收益"的方法教训保留，作为结果已被本节取代。

### 31.3 退化定位：census 说清楚了放进来的是什么

回放两侧的链接命令（`dump.sh BENCH upf_rec0` / `upf_rec1`，两个 label 各自
有自己的构建目录，所以拿到的就是被计时的那两个二进制的普查）。

**541.leela_r —— 14 个候选被放开，只有一条落地，而它不该落地：**

```
placed in UCTSearch::think(int,int)  for UCTNode.cpp:197
  in UCTSearch::play_simulation(KoState&, UCTNode*)   layer=callee
  count=767  avg=13  max=579
  src=L1:0.982/L2:0.013/L3:0.005/dram:0.000   cachemiss=0.005
  slowlat=280.1  exposed=9.0  dist=1
```

平均延迟 13 周期、98.2% 命中 L1、缺失率 0.5%——这不是延迟负载。它通得过
`isDelinquentLoad` 靠的是 `slowlat=280.1`，而 280 来自 `max=579` 那 0.5% 的
尾巴；`exposed=9.0` 越过配置里的 `minexposed 4` 即算合格。`dist=1` 意味着
只提前一次迭代，即使那 0.5% 真缺失也盖不住 280 周期。插入点在
`play_simulation` 的克隆片里，而这是 leela 的递归核心。

同一批里唯一真有内存压力的 `TTable.cpp:45`（avg=65、L2 占 27.2%、
tlbwalk=28.7%、`exposed=61.0`）反而死在 `Slice@3537`。这个选项在 541 上
放进来的是最差的一条，放不进来的是最好的一条。

**502.gcc_r —— 5423 个候选被放开，54 条落地，全部是冷的：**

`Inline@3301` 这一桶从 5423 归零，散到 `Slice@3618`(+2140)、`Profit@6054`
(+783)、`Slice@3962`(+752)、`Slice@3588`(+565)、`Slice@3874`(+391) 等处，
净存活 54 条（1.0%），分布在约 35 个不同函数里（最大一簇 `expand_binop`
6 条），没有可归因的形状。按 profile 载入样本占比：最小 0.00005%、
中位 0.0038%、**最大 0.0755%**，44/54 低于 0.02%。

**500.perlbench_r —— 新增 11 条里只有一条是真的：**

其中 4 条是同一个候选的重复落点（`iter=2076/2077/2100/2101`）：

```
hv.c:352 in Perl_hv_common   count=16088  avg=29  max=1160
  slowlat=739.3  exposed=25.0  →  占 profile 载入样本 0.503%
```

其余 7 条 count 为 1094 / 426 / 245 / 43，占比均在 0.034% 以下。

### 31.4 一个统一门限同时分开了这三者

`-prefetch-min-profile-count-share`（`UniversalDataPrefetch.cpp:646`，
默认 **0.0** 即关闭）是 pass 里唯一一个问"这条负载占**程序**多大份量"的
判据，且在候选循环最顶上、对所有 layer 一视同仁地问（`:7473`）。
把它设成 0.001（0.1%）重放 census（用 pass 自己的分母，不是外部估算）：

| 子项 | rec1 原置放 | 加 0.1% 门限 | 留下来的是什么 |
|---|---|---|---|
| 541.leela_r | 2 | **0** | 递归选项那条（0.078%）与原有那条（0.011%）都被剔除 |
| 500.perlbench_r | 28 | **4** | **正好是 `hv.c:352` 那一簇**（0.503%） |
| 502.gcc_r | 266 | **8** | 全是 `bitmap_elt_ior`（cachemiss 3–6.5%、slowlat 660/1113/319）与 `mark_insn`；54 条新增全剔除 |

同一个数字同时拿掉了 502 的 −0.88% 和 541 的 −0.53%，保留了 500 的 +0.54%
的唯一可信来源。这是第一个不靠逐子项特判就能做到这件事的判据。

两条限制必须同时记下：

1. **"500 的收益来自 `hv.c:352`" 是推断，不是测量。** 依据是它 count 比同批
   其余候选大 240 倍、`slowlat` 739 对 216/226/72/71.6。要证实得跑门限 A/B。
2. **风险很大。** 0.1% 会把 502 的默认路径从 253 条 prfm 砍到 9 条。若那
   244 条整体在赚钱，这就是一次大退化。这是当前最大的未知数，§31.5 的
   A/B 就是去测它。

外部估算分母（`llvm-profdata show --sample` 打印的 `Count=` 之和）在 525 上
算出 119%，说明它对含内联调用点的 profile 会低估；上表三个子项是用 pass
自己的分母重放验证的，其余子项的占比分布只能作参考。

顺带确认一笔旧欠账：**重复落点确实存在**（500 的 `hv.c:352` 一个候选落 4 次，
541、502 亦有），`generatePartialInlinePrefetch` 的去重会成倍放大上述开销。

### 31.5 count-share 定值 A/B：500 赚 0.45%、502 不动

2026-09-21 06:54 起，`upf_tools/scripts/run_queue_countshare.sh`，
502.gcc_r 与 500.perlbench_r，两组换位 ×10 轮：

```
cs0 = --define mincountshare=0        cs1 = --define mincountshare=0.001
```

两侧都传真实旗标、只差一个数字。已确认链接结果不同：502 的
`cs0` 253 条 prfm、`cs1` 9 条，与 31.4 的 census 预测（235→8 个置放）一致。

验收：502 不退化 **且** 500 不丢掉那 +0.54%。

这次测量服务于"把份量并进 `isProfitable()`"的实现方向（不是为了直接发布
这个旗标）：两种形状切的是同一刀，而"砍掉冷尾到底赚不赚"是两者都绕不开的
同一个数。

**结果**（`swap_merge.py`，符号约定"正 = cs0 更慢"，即正值表示门限有收益）：

| 子项 | 组1 均值 | 组2 均值 | 效应 | 95%CI | 半宽 | 槽位偏置 |
|---|---|---|---|---|---|---|
| 502.gcc_r | −0.30 s | +0.00 s | **−0.07%** | [−0.23%, +0.10%] | 0.16% | +0.07% |
| 500.perlbench_r | +2.00 s | +1.30 s | **+0.45%** | [+0.26%, +0.63%] | 0.18% | −0.09% |

日志：`upf_tools/results/countshare.{502,500}.log`。502 基准中位数 226 s，
500 为 370 s。

两条验收都过：502 的区间含零（门限把 253 条 prfm 砍到 9 条，时钟没有反应），
500 越过零并且和递归内联那 +0.54% 同量级。

**但这两个数的可信度不一样，而当时看不出来。** 502 的"不动"是一个区间含零
的结论，对布局不敏感——它说的是"砍掉 244 条 prfm 没有可测的代价"，这个陈述
在任何布局下都成立。500 的 +0.45% 是一个 0.45% 的单子项效应，而 §31.8 随后
测出 500 的布局带宽本身就有 1.4%。**所以这张表的第二行已经作废**，第一行
仍然有效。当时写下的"500 不丢掉那 +0.54%"这一验收条件，事后看是在比较两个
都不可归因的数。

### 31.6 这一节更新了什么

- 取代 §29.5 的 A/B 结论（+98.67% → −0.88%，方向相反）。
- 设计文档 §5.2 的 `-prefetch-partial-inline-recursive` 条目随本节改成
  "已测、两处退化、保持关闭"。
- `-prefetch-min-profile-count-share` 从"默认 0、未测"升级为统一门限的
  候选载体，定值 A/B 在 §31.5。
- **§31.8 之后需要再读一遍本节**：§31.2 里 500 那 +0.54% 不可归因，
  所以"两处退化、一处改善"应读作"两处退化、一处不可归因"。退化侧
  （502 −0.88%、541 −0.53%）没有被推翻，`-prefetch-partial-inline-recursive`
  保持关闭的理由不变——它本来就是被退化挡住的，不是被那一处改善支持的。

### 31.7 两个旗标一起开：两个子项都是零

2026-09-21 起，`upf_tools/scripts/run_queue_combined.sh`，两组换位 ×10 轮：

```
def  = --define recinline=false --define mincountshare=0      (默认,参照)
comb = --define recinline=true  --define mincountshare=0.001  (两个都开)
```

问的是 §31.4 提出的那个组合：递归内联把冷候选放进来，count-share 门限把
冷候选切掉，两者叠加应当只留下热的那几个。

**结果**（符号约定"正 = def 更慢"，即正值表示组合有收益）：

| 子项 | 组1 均值 | 组2 均值 | 效应 | 95%CI | 半宽 | 槽位偏置 |
|---|---|---|---|---|---|---|
| 502.gcc_r | +0.80 s | −0.50 s | **+0.07%** | [−0.17%, +0.31%] | 0.24% | −0.29% |
| 500.perlbench_r | −0.20 s | +1.10 s | **+0.12%** | [−0.12%, +0.37%] | 0.25% | +0.18% |

日志：`upf_tools/results/combined.{502,500}.log`。

502 的好消息是实的：组合配置**没有**带回 §31.2 那 −0.88%，区间含零。
递归内联单独开是退化，加上门限之后退化消失，这与 §31.4 的 census 说法
一致（门限切掉的正是递归内联放进来的 54 个冷候选）。

500 就是当时那个说不通的地方。三个数摆在一起：

```
500 + 递归内联        29 条 prfm   +0.54%  CI [+0.33, +0.72]
500 + 门限 0.001       0 条 prfm   +0.45%  CI [+0.26, +0.63]
500 + 两个都开         4 条 prfm   +0.12%  CI [−0.12, +0.37]   零
```

"把好的放进来"赚、"把坏的砍掉"也赚、两个一起做不赚。没有任何可加模型
能产生这个。参照侧不是解释：`upf_def`/`upf_cs0`/`upf_rec0` 三个 sha256
不同，但 `.text` 和 LOAD 段逐字节相同，差异全在 `.debug_*` 里的构建路径。

**§31.8 是这个矛盾的答案：三个数都不可归因，矛盾本身是假的。**

### 31.8 布局对照：同一份源码，四种布局，跨度 1.4%（2026-09-22）

**问的是什么。** 至今所有零差对照（523 +0.56%、502 +0.04%）都把**同一个
二进制**放进两个槽位，只改标签，所以它测的是槽位——轮内运行顺序、两个构建
目录、页缓存——对二进制本身一无所说。但预取器 A/B 是要改二进制的：插进或
拿掉十几条指令，会平移它们之后每一个函数的对齐，而在一个分支密集的解释器上
这件事是有代价的。这个代价在本机从来没有被测过。

**单一变量。** `ld.lld --randomize-section-padding=<seed>`，按种子在输入节
之间插入填充。两个种子给出源码相同、旗标相同、布局不同的两个构建。**两侧
都加填充**，而不是一侧加一侧不加，这样"填充本身的体积代价"在两侧都有、会
抵消，剩下的只有布局。两侧还都带**默认**预取器配置，也就是 §31.2/§31.5/§31.7
三个 A/B 共用的那个参照侧，所以这个数直接适用于它们。

两对独立种子，因为一对读出零是弱证据，而一对读出半个百分点就是结论。

**命令**（`upf_tools/scripts/run_queue_layout.sh`，REPS=10，绑核 383）：

```
pa=pad1  pb=pad2  |  pc=pad3  pd=pad4
DEF = --define recinline=false --define mincountshare=0
每对两组,组2 换位;swap_merge.py 从一个日志里读两组
```

**原始轮次**（单位 s，`upf_tools/results/layout.500.log`）：

```
pa/pb 组1  pa: 371 372 371 370 369 369 371 372 372 372
           pb: 368 369 368 366 361 361 366 368 369 378
pa/pb 组2  pb: 367 368 369 367 366 368 368 370 369 368
           pa: 371 375 371 371 371 371 371 371 371 371
pc/pd 组1  pc: 373 369 369 368 368 369 366 369 368 368
           pd: 371 371 374 370 369 370 371 371 370 370
pc/pd 组2  pd: 371 371 371 368 369 369 369 369 368 369
           pc: 370 369 368 369 368 368 368 368 369 365
```

**统计量：**

| 种子对 | 组1 均值 | 组2 均值 | 效应 | 95%CI | 半宽 | 槽位偏置 |
|---|---|---|---|---|---|---|
| 1 vs 2 | +3.50 s | +3.40 s | **+0.93%** | [+0.57%, +1.30%] | 0.37% | −0.01% |
| 3 vs 4 | −2.00 s | −1.20 s | **−0.43%** | [−0.65%, −0.21%] | 0.22% | +0.11% |

**结论。** 两对都显著，符号相反，四种布局之间张开 ≥1.4%。槽位偏置 −0.01%
和 +0.11%，接近零——测量机制本身是干净的，它诚实地报告"这两个二进制差了
X"。**问题不在测量，在归因**：任何真实代码改动同时也在重排代码，两者在
这套 A/B 里无法分离。

顺带解释了一件一直没想通的事：500 那个"可疑地一致"的 17/20 符号检验
（§31.2）——那不是噪声小，是一个**固定的布局差**被反复测到。同一对种子的
两组之间符号检验也是 1/10 和 10/10 这种极端值，正因为它测的是一个真实
存在的、固定的差别。

**作废的结论：**

- §31.2 递归内联在 500 上的 **+0.54%**
- §31.5 门限在 500 上的 **+0.45%**
- §31.7 组合配置在 500 上的 **+0.12%**（它本来就是零，现在是"不可归因的零"）
- 以及 §31.7 里那个"三个数说不通"的矛盾——三个数都不可归因，矛盾是假的

**没有**作废的结论：502 的 −0.88%（§31.2）和 541 的 −0.53%（§31.2）。
它们的布局敏感度还没测过，而且验收标准是"无劣化子项"，一个不确定是否为
布局的劣化仍然挡在门口。502 的布局对照在 §31.10。

**对测量协议的修改**（**待写进 skill**，写入被权限拦住，见本节末）：
**任何 <1% 的单子项结论都必须配一个同源不同布局的对照**，否则不成立。
原来的规则只要求越过 2.8% 同二进制噪声底噪和做换位对照，这两条都不覆盖
跨构建的布局项。

规则还有一处不对称，决定要不要花这 5 小时的时候得记住：这个对照**作废
增益**，但对**退化**只是"尚未排除"——验收标准是"无劣化子项"，所以一个
没做过布局对照的 <1% 增益不是结论，一个没做过布局对照的 <1% 退化也不是
可以忽略的理由。

待办：把上面两段写进 `universal-data-prefetcher` skill 的
"Measuring a heuristic on SPEC" 一节，紧跟"Run every pair twice with the
slots exchanged"之后。现成的脚本有两个：`run_queue_layout.sh`（500）与
`run_queue_layout_502.sh`（502），照抄任一个即可。

**一处自我更正（2026-09-23）。** 本节当时的措辞容易被读成"本机上任何 <1%
的单子项结论都不可归因"，那是把 500 的结果当成了主机常数。§31.10 的 502
对照否掉了这个读法：**布局带是逐子项的量**。500 四种布局张开 ≥1.4% 且两对
种子符号相反；502 四种布局全部落在 0.5% 以内，两对种子同号，带宽 ±0.3%。
本节真正成立的是那条**程序性**规则——<1% 的单子项结论必须配一个同源不同
布局的对照——而对照的**结果**必须在那个子项上实测，不能从另一个子项借。
换句话说，500 上"不可归因"，502 上是"带宽 ±0.3%，比它宽的效应可归因"。

### 31.9 链式流水的 9 子项普查：只在 502 开火（2026-09-22）

**问的是什么。** `-prefetch-chain-pipeline`（zlib 工作带来的变换，见
`universal-prefetcher-zlib-optimization.md`）在 SPEC 上做什么。两个子问题：
旗标关闭时补丁是否真的惰性，以及旗标打开时打在哪里。

**方法。** `upf_tools/scripts/census_chain.sh`，重放每个子项归档的 ThinLTO
链接命令（`dump.sh`），记 `.text` 的 sha256 与 `prfm|prfum` 计数。三轮：
`off-pre`（打补丁**之前**重建）、`off-post`（打补丁之后、旗标关）、
`on`（旗标开）。`off-pre` 必须赶在重建之前跑，否则惰性这件事就只能靠 A/B
去测，而 A/B 测不出它。

标签的坑：`upf_base` 是 A/B 的**预取器关闭**侧，里面没有 upf 链接命令，
所以 9 个子项里 8 个用 `upf_opt`、525.x264_r 用 `upf_cen`（3 条链接命令）。
第一次跑时用 `upf_base` 导致 8/9 子项 rc=1。

**结果一：旗标关闭时逐字节惰性。**

`off-pre` 与 `off-post` 的 11 个二进制（9 子项，525 有 3 个）`.text` sha256
**全部相同**，prfm 计数全部相同：

```
500 ae687d16f396 prfm=17   502 4dbabba516bc prfm=393   505 40d4a9ae9edf prfm=6
520 5d01d67e0d7a prfm=1    523 274c702ab8c1 prfm=22    531 9c98152bfc01 prfm=0
541 86e4e5589015 prfm=7    557 1a0542b29d27 prfm=2
525 4e299a8b79c0/aa53e39b5ec7/17c6b5a2645b prfm=0/0/64
```

这是 identity 而非统计：不需要区间，也不需要轮次。为了让这句话成立，
复核时把原补丁对 `maskKeepsAddressInBound` 的 zext/sext 穿透**回退**了——
那个函数在默认打开的路径上，不回退这一列就会变。

**结果二：旗标打开时只有 502 变。**

`on` 一轮里 502 的 `.text` 从 `4dbabba516bc` 变成 `69754be83dfa`，
prfm 393→398；其余 8 个子项的 sha256 与 `off` 完全相同。新增 5 处：

| 函数 | 位置 | iter | count | 剖析 src |
|---|---|---|---|---|
| `execute_rtl_pre` | gcse.c:3570 | 74 | 32 | L1 0.906 / L2 0.062 / L3 0.031 |
| `reload` | reload1.c:1616 | 441 | 44 | L1 0.465 / L2 0.465 / L3 0.070 |
| `find_interesting_uses_stmt` | ./tree-flow-inline.h:668 | 78 | 52 | L1 0.365 / L2 0.577 / L3 0.058 |
| `vect_mark_stmts_to_be_vectorized` | ./tree-flow-inline.h:668 | 98 | 52 | 同上 |
| `execute_vrp` | tree-vrp.c:4684 | 31 | 262 | L1 0.786 / L2 0.153 / L3 0.061 |

五处全部 `dist=1`，这是该 pattern 的定义而不是巧合。

**拒绝原因的收支完全对上。** 旗标打开后被释放的候选：
`Indirect@5348` 3108→3098（−10）、`Indirect@5650` 1242→1241（−1），共 11 个。
它们的新去向：5 个置放、`ChainCover@5763` 3 个（门槛）、`ChainRead@7266`
1 个（四档读法都不适用）、`Indirect@5517` +1、`Profit@6315` +1，共 11 个。
没有候选凭空出现或消失。

**普查脚本的一个缺陷要记下来**：summary 里 `chainphi`/`placed`/`chainmsg`
三列全是 0，因为它 grep 的是 `[Chain PHI]` / `[DirectionBChain]` 这类
`LLVM_DEBUG` 标记，而本机构建 assertions off，这些标记不打印。这三列
不可读，证据全在 `.text` 哈希和 prfm 计数上;`-prefetch-verbose-dump` 的
`placed`/`rejected` 行是照常打印的，上面两张表都是从那里来的。

**门槛问题的一半答案。** 5 处开火最小 iter=31，约为
`-prefetch-chain-min-iteration` 默认值 8 的 4 倍，所以 8 到 31 之间任何
取值选出同一批——**SPEC 说不出这个旋钮该是多少**。另一半答不出来，因为
被拒一侧的 iter 拿不到：`rejected` 行不带 `iter=`，而 assertions off 的
构建里 `LLVM_DEBUG` 不打印。这是仪表缺口，不是结论，修法见"改进建议"。

**结论。** 该变换在 SPEC 上是一个单子项、5 处置放的改动，而
`universal-prefetcher-zlib-optimization.md` §6.4 预期的四个链式子项
（505/523/531/525）一个都没开火。它在 SPEC 上的唯一载体是 502，而 502 的
布局带宽先得测出来（§31.10），否则那 5 处的 A/B 读不出意思。

### 31.10 502 的布局对照：带宽 ±0.3%，与 500 差一个数量级（2026-09-22/23）

**问的是什么。** §31.8 在 500.perlbench_r 上测出四种布局张开 ≥1.4%，并由此
作废了三个 <1% 的增益结论。502.gcc_r 上要问同一件事，但动机是两个，而且
性质不同：

1. §31.2 那 −0.88%（递归内联）里有多少是布局。500 的教训对**增益**是
   "作废"，对**退化**不是——验收标准是"无劣化子项"，一个可能是布局的
   −0.88% 仍然要先被排除，才能让 `-prefetch-partial-inline-recursive` 动。
2. §31.9 的 5 处链式置放要 A/B，而 502 是 `-prefetch-chain-pipeline` 在
   SPEC 上唯一的载体。没有 502 的布局带宽，那个 A/B 没有参照。

**单一变量与协议。** 与 §31.8 逐条相同：`ld.lld --randomize-section-padding`
的种子；**两侧都加填充**，所以填充的体积代价在两侧抵消，剩下的只有布局；
两侧都带默认预取器配置（`recinline=false mincountshare=0`），也就是 §31.2
那个参照侧；两对独立种子；每对两组换位，由 `swap_merge.py` 把槽位项分离
出来而不是假设它为零。

**命令**（`upf_tools/scripts/run_queue_layout_502.sh`，REPS=10，绑核 383）：

```
qa=pad1  qb=pad2  |  qc=pad3  qd=pad4
DEF = --define recinline=false --define mincountshare=0
每对两组,组2 换位;swap_merge.py 从一个日志里读两组
```

**原始轮次**（单位 s，`upf_tools/results/layout.502.log`，共 80 轮）：

```
qa/qb 组1  qa: 226 227 227 226 226 226 226 226 226 227
           qb: 226 227 226 226 226 226 226 226 226 226
qa/qb 组2  qb: 226 224 224 226 226 227 225 225 226 226
           qa: 226 226 226 226 226 224 225 225 227 226
qc/qd 组1  qc: 226 226 226 225 226 228 226 226 226 226
           qd: 225 226 226 226 225 226 225 226 225 225
qc/qd 组2  qd: 225 225 225 225 225 226 226 226 226 226
           qc: 228 228 225 225 227 225 226 226 225 224
```

**统计量**（base median 226.0 s）：

| 种子对 | 组1 均值 | 组2 均值 | 效应 | 95%CI | 半宽 | 槽位偏置 |
|---|---|---|---|---|---|---|
| 1 vs 2（qa−qb） | +0.20 s | +0.20 s | **+0.09%** | [−0.12%, +0.30%] | 0.21% | +0.00% |
| 3 vs 4（qc−qd） | +0.60 s | +0.40 s | **+0.22%** | [−0.05%, +0.49%] | 0.27% | −0.04% |

**结论。** **502 的布局带是 ±0.3%**，比 500 窄一个数量级。两对种子都不显著
（两个 CI 都含零），符号一致（qa/qc 都略慢），跨四种布局的极差 ≤0.5%。
槽位偏置 +0.00% 与 −0.04%，与 502 固定二进制的零差对照（+0.04%）吻合到
小数点后两位——**固定二进制的对照在 502 上确实是槽位项的良好估计**，而在
500 上不是。

两件事因此可以说了：

- **§31.2 的 502 −0.88% 不是布局。** 它是布局带宽的三倍，落在带外，符号
  在两个槽位上都成立。递归内联在 502 上确实退化，这个退化继续挡在
  `-prefetch-partial-inline-recursive` 的门口。
- **502 上 >0.3% 的单子项效应可以归因。** §31.8 那条"<1% 不可归因"的话
  在 500 上成立，在 502 上不成立；布局带是逐子项的量，必须逐子项测
  （已在 §31.8 末尾更正）。链式 A/B 因此有了分母，见 §31.12。

**为什么两个子项差这么多**（推测，未验证）：500.perlbench_r 是分支密集的
解释器，其热路径对指令 cache 与分支预测器的别名极敏感，填充平移了每一个
函数的对齐；502.gcc_r 的热点分散在几十个 pass 上、单个循环占比低，任何
单处对齐的改变都被摊薄。这只是解释，不是预测——第三个子项的带宽仍然要测
才知道。

### 31.11 给 `rejected` 行补上 `iter=`：门槛的另一半答案（2026-09-23）

**问的是什么。** §31.9 只答出门槛问题的一半：5 处开火的最小 IterTime 是 31，
所以 8 到 31 之间任何取值选出同一批。另一半——**被拒的候选是在多少上被拒
的**——当时拿不到，因为 `-prefetch-verbose-dump` 的 `rejected` 行不带
`iter=`，而本机 assertions off，`LLVM_DEBUG` 不打印。这是仪表缺口。

**改动。** `reportRejection()` 里加一行，取的是 `placed` 行已经在调用的同一个
`estimateIterationTime(C.L)`，没有新计算也没有新失败模式：

```cpp
OS << " iter=" << (C.L ? estimateIterationTime(C.L) : 0);
```

Layer 3 的候选挂在调用链而不是循环上，`PrefetchCandidate::L` 为空，故有判空。
109/109 lit 通过；`safety-pointer-sanitization.ll` 上读出
`exposed=396.0 iter=6 reason=Indirect@5517`。

**一个花了 25 分钟的教训。** 第一次普查回来 370 条 `placed`、**零条**
`iter=`。原因是 ThinLTO 下这个 pass 跑在 `ld.lld` 的 LTO 后端里，不在 `opt`
里——`ninja -C build_relase opt` 重建的那个二进制根本没参与链接。必须
`ninja -C build_relase clang lld`。plan 文件里"`ninja opt` only. Nothing else
consumes the dump."那句是错的，已改。

**结果：502 上链式候选的被拒侧**（`dump.sh 502.gcc_r upf_opt
-Wl,-mllvm,-prefetch-chain-pipeline`，28563 条带 `iter=` 的 rejected 行）：

| 函数 | 位置 | IterTime | 拒绝原因 |
|---|---|---|---|
| `tree_estimate_probability` | predict.c:831 | 6 | `ChainCover@5763` |
| `tree_estimate_probability` | predict.c:831 | 6 | `ChainCover@5763` |
| `tree_estimate_probability` | predict.c:831 | 6 | `ChainCover@5763` |
| `find_interesting_uses_stmt` | ./tree-flow-inline.h:668 | 14 | `ChainRead@7266` |

**验收门达成。** 三个 `ChainCover` 拒绝的 IterTime 全部**低于**门槛 8，没有
任何一个在门槛之上——所以 §31.9 那张收支表把每个候选归给哪个门，是对的。
如果有一个报出 8 以上的 IterTime，那说明拒绝它的不是这道门，收支表就错了。

**门槛区间，两头都封上了。** 把两个负载的实测点放在一起：

```
被拒（SPEC，门槛拒）        6   6   6
zlib 开火并有实测收益                   15        （+1.09%，zlib 文档 §10.2）
被拒（SPEC，读法不适用）              14          （不是门槛拒的，不约束门槛）
开火（SPEC）                                31  74  78  98  441
```

门槛取 (6, 15] 之间任何值，在**所有已测负载上选出完全相同的一批**：SPEC 的
5 处照旧开火、3 处照旧被拒，zlib 的链槽照旧开火。取到 16 以上就丢掉 zlib 的
+1.09%；取到 6 以下就放进 SPEC 那三个 `predict.c:831`（未测，但它们正是
Step 10 那个"太瘦的循环"担忧所针对的形状）。默认值 8 落在这个平坦区间内部。

这把 zlib 文档 §6.2 那句"8 是最过拟合的一项"改成了一个更准确的说法：
**8 这个具体数字仍然是任意的，但它的后果不是**——整个 (6, 15] 区间行为
相同，而这个区间的两端各由一个独立负载钉住。§9.5 与 §6.2 里把区间写成
"8 到 31"是错的：31 是开火侧的**最低**点，不是上界，门槛真取 31 就会丢掉
zlib；上界是 15。已在 zlib 文档就地更正。

**没有回答的问题。** 那条 `ChainRead@7266`（`./tree-flow-inline.h:668`，
iter=14）与两处**成功置放的同一源码行**（iter 78 和 98）形成对照：同一行
在两个内联上下文里四档读法都适用，在第三个里都不适用。差别在哪没查，列为
只读待办。

### 31.12 在跑：502 的链式 A/B（2026-09-23 起）

`upf_tools/scripts/run_queue_chain_502.sh`，`-prefetch-chain-pipeline`
off（tag `coff`）vs on（tag `con`），两侧同带 `pad=1` 把布局扰动固定住，
两组换位，REPS=10，日志 `upf_tools/results/chain.502.log`。代价约 2.5 小时。

起跑前验过链接确实生效：`coff` 253 条 prfm、`con` 258 条，差 5，正是 §31.9
普查里那五处。（绝对值与 §31.9 的 393/398 不同，因为那里重放的是归档链接
命令，没带 `recinline=false`/`mincountshare=0`/`pad=1`；差值一致才是要点。）

**验收门是不对称的**，因为本 pass 的验收标准是"无劣化子项"：

- 效应 CI 落在 §31.10 的 ±0.3% 带**以内** → 不可归因，照样写进文档，旗标
  因证据不足而保持默认关，而不是因为反证
- CI 越过带、为**增益** → 该变换在 zlib 之外第一次有 SPEC 证据；仍不足以
  翻默认值，那需要第二个会开火的子项，而普查说 SPEC 没有
- CI 越过带、为**退化** → 永久否决打开这个旗标

