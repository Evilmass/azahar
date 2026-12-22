# 基于 Citra 2104 的 MHXX 帧率修复方案

本方案针对 **3DS MHXX 日版 v1.4.0，Title ID `0004000000197100`**。目标是保留 60 FPS 的画面与动作更新，同时修正游戏中按“每次更新”计算、因提高帧率而改变的战斗行为。

这是代码设计与移植方案，尚未修改模拟器实现。所有新增挂钩必须先通过 3DS 二进制核验，不能把 Switch MHGU 的地址、对象布局或攻击参数直接用于 MHXX。

## 1. 依据与当前基线

- 用户指定的 [MHGURecomp issue #23](https://github.com/morerokk/MHGURecomp/issues/23) 及其全部 50 条评论，本轮已读取。
- 原始 `refs/heads/2104`：`70403123c`。
- 当前工作分支 `2104-mhxx-60fps`：`0ddc74dcf`，已有 `MhxxFpsFixes`、Dynarmic/DynCom 取指拦截、CRO 登记及相关测试。
- 本地 MHGURecomp 源码：`8c83116b1319660e220e040891de7623dcd655cb`。重点核对 `runtime/hle/atkstep.c`、`shellstep.c`、`pushstep.c`、`poslock.c` 与 `docs/STATUS.md`。

issue 不是一个通用的“模拟器计时核心错误”。已找到的原因包括：命中停顿只有一次更新、攻击窗口两端与姿态采样错位、每次更新重复做身体推挤、个别怪物按更新次数积分，以及固定的一帧位置锁定在高帧率下多持续了若干更新。应在相应游戏指令处修正，不以全局降低 `CoreTiming`、CPU 或 GPU 的更新频率解决。

关键上游证据：

| 问题 | 上游说明 / 提交 | 本分支情况 |
| --- | --- | --- |
| 贯通弹命中后的停顿与会心距离 | [停顿原因](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7141133318)、[后续验证](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7219948078) | 已有 W04/W10 停顿、减速及 age 网格逻辑 |
| 烬灭刃黑尾砸地不扣血 | [窗口末端原因](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7221341450)、[fb4ce81](https://github.com/morerokk/MHGURecomp/commit/fb4ce81a62dec57fa3d426624de34d4baab9b142) | legacy `ApplyAtkPre` 已有末端补偿 |
| 镜花水月反击过早 | [窗口起点讨论](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7242270524)、[b109b1b](https://github.com/morerokk/MHGURecomp/commit/b109b1bf9f2e724e9ea51450f14295efc9ba008f) | legacy 路径已有初版起点补偿 |
| 太刀勇气气刃无双斩漏判 | [2a411a9](https://github.com/morerokk/MHGURecomp/commit/2a411a9106dae4c86c4e04c998d969fb92da009b) | legacy 路径缺少动作中途生成攻击的姿态补偿 |
| 大剑蓄力斩高帧率漏掉头顶弧段 | [报告](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7722157913)、[12a9d8a](https://github.com/morerokk/MHGURecomp/commit/12a9d8af997e47bb41442d17e6af40eb49ac0e2d) | 缺少该提交针对延迟开窗的修正 |
| 身体推挤导致被怪物带走、翻滚位移变化 | [原因](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7680692706)、`pushstep.c` | 已有 30 Hz 推挤采样，另加了上游此文件没有的平滑切片 |
| 奇怪龙贴墙后立即掉落 | [99ad409](https://github.com/morerokk/MHGURecomp/commit/99ad409a6b5d150857e2b049fbdda7b7a9de9aab)、[0.23.1 说明](https://github.com/morerokk/MHGURecomp/issues/23#issuecomment-7848419733) | 尚无 `poslock` 挂钩 |

注意：当前默认启用的是 `combat30_atk_enabled`，legacy `ApplyAtkPre` 只在相应回退模式下运行。不能只补 legacy 公式，再声称默认模式已经包含最新修复。默认 combat30 会把一次攻击更新的 `SYS_STEP` 临时改为 0 或 2，这与上游 `atkstep.c` 的窗口补偿是两种不同算法，需要分别验证。

## 2. 必须先满足的实现约束

按照仓库 `AGENTS.md`，修复层只能使用取指覆盖、私有 SVC 和 `0x000F0000+` 的未映射虚拟跳板。不得写客机代码、CRO 镜像、`.text` 洞区，也不得由补丁处理器直接写客机数据或栈。

本方案的具体边界是：**SVC 读取游戏数据、计算结果并修改寄存器；游戏原有的 store 指令在原有客机地址执行，完成正常的游戏状态更新。** 如果连原有 store 所写的游戏状态也必须与未修复运行完全相同，就无法修正物理和判定结果。

现有实现需要迁移的直接写入包括：

- `ApplyAtkPre` 写 `AT_DELAY/AT_OPEN`；combat30 写全局 `SYS_STEP` 和 `AT_HIT_MARK`。
- `push_frame` 向客机栈额外写 LR、对象地址，再把 LR 改成虚拟返回跳板。
- `GridBefore/GridAfter`、W04/W10 post 回写弹丸位置、age、重装计时。
- `PushSnapshotAndSlice`、跳跃与注意力等辅助函数回写对象字段。

这些代码证明当前实现没有完全满足零客机内存修改要求。不能继续在入口/post 包装器上叠加直接数据写入。

建议让生产挂钩使用以下只读接口；离线数学模型可以另外保留自己的可写测试数据：

```cpp
class ReadOnlyMemoryView {
public:
    virtual ~ReadOnlyMemoryView() = default;
    virtual bool IsReadable(VAddr addr, std::size_t size) const = 0;
    virtual u8 Read8(VAddr addr) const = 0;
    virtual u16 Read16(VAddr addr) const = 0;
    virtual u32 Read32(VAddr addr) const = 0;
};
```

`IsReadable` 必须检查整个访问范围，避免只验证起始字节。生产辅助函数不提供 `Write*`，也不访问可写客机指针。

## 3. 攻击窗口：补齐三个分支，避免重复修正

推荐先以最新上游 `atkstep.c` 的窗口补偿作为标准路径；将更强的 combat30 判定采样保留为独立实验选项。两种路径互斥，同一攻击不同时应用窗口偏移和 30 Hz 倒计时。

令 `step` 为实际游戏帧步长（60 FPS 通常为 1，30 FPS 为 2），`speed` 为攻击倒计时采用的动作速度。`grid = 2 * speed`，`extra = (2 - step) * speed`。

在**攻击窗口真正新建/重新启动时**计算一次，分三类处理：

1. 猎人的直接武器攻击在动作中途生成：先从 delay、再从 open 扣除 `extra`，补偿前一帧姿态与首次倒计时之间的差异。这是太刀修复。
2. 猎人的攻击在动作开头生成、delay 超过一个原生更新：把首次和末次检测对齐到 30 FPS 网格，并提前 `extra`。这是大剑修复。
3. 其余情况：保留镜花水月的首次检测对齐；怪物攻击额外延长到 30 FPS 的末次检测。这覆盖黑尾砸地。

以下是可独立提取为 `mhxx_attack_window.h` 的纯计算核心。只计算初始参数，不写客机内存，也不负责检测窗口开始事件：

```cpp
#include <algorithm>
#include <cmath>

struct AttackWindow {
    float delay;
    float open;
};

inline AttackWindow ComputeAttackWindow(AttackWindow w, float step, float speed,
                                       float motion_frame, bool hunter_weapon,
                                       bool monster_attack) {
    constexpr float eps = 0.001f;
    constexpr float native_step = 2.0f;
    if ((!hunter_weapon && !monster_attack) ||
        !std::isfinite(step) || step <= 0.0f || step >= 1.99f ||
        !std::isfinite(speed) || speed <= 0.0f ||
        !std::isfinite(w.delay) || !std::isfinite(w.open) || w.open <= 0.0f ||
        (hunter_weapon && !std::isfinite(motion_frame))) {
        return w;
    }

    const float grid = native_step * speed;
    if (!std::isfinite(grid) || grid <= 0.01f) {
        return w;
    }
    const float d0 = std::max(w.delay, 0.0f);
    const float end = d0 + w.open;
    if (!std::isfinite(end)) {
        return w;
    }
    const float extra = (native_step - step) * speed;
    const float half_update = 0.5f * step * speed;
    const bool along_motion = hunter_weapon && motion_frame > step * speed + eps;
    const auto grid_end = [grid](float x) {
        return grid * std::ceil(x / grid - 0.001f);
    };

    if (hunter_weapon && !along_motion && d0 > grid + eps) {
        const float first = grid_end(d0) - extra - half_update;
        const float last = grid_end(end) - extra - half_update;
        return {first, std::max(last - first, eps)};
    }

    if (along_motion) {
        if (d0 > extra) {
            return {d0 - extra, w.open};
        }
        return {0.0f, std::max(w.open - (extra - d0), eps)};
    }

    const float first = grid * std::max(1.0f, std::ceil(d0 / grid - eps)) - half_update;
    if (first > d0 + eps && first < end) {
        w.delay = first;
        w.open = end - first;
    }
    if (monster_attack) {
        const float last = grid_end(end);
        if (last > end + eps) {
            w.open += last - end;
        }
    }
    return w;
}
```

上游输入的数学检查示例（不是 MHXX 实机攻击参数）：

| 输入 | `step` | 输出 `(delay, open)` |
| --- | --- | --- |
| 大剑型：`(38, 10)`，`speed=1`，动作开头 | 2 | `(38, 10)` |
| 同上 | 1 | `(36.5, 10)` |
| 同上 | 0.25 | `(36.125, 10)` |
| 太刀型：`(0, 10)`，`speed=1`，动作中途 | 0.25 | `(0, 8.25)` |
| 无 delay 的反击：`(0, 15)`，`speed=1`，动作开头 | 1 | `(1.5, 13.5)` |

接入时，应定位 MHXX 创建/重启攻击的原有参数计算点，以及写入 `AT_DELAY/AT_OPEN` 之前的寄存器生产指令。私有 SVC 修改对应 VFP 输出寄存器，回到真实代码的下一条指令，由原有 `VSTR` 写入对象。不要把该函数直接接到每次 update 的入口，也不要使用固定攻击 ID 只针对大剑打补丁。

若采用“观测 delay/open 上升”的开始检测，需要区分对象复用、重新启用和同帧重复调用；读档后不能把一个已修正的窗口再次当作新窗口。优先挂钩实际初始化事件，从客机生命周期取得开始信息。

## 4. 保留 combat30 时的必要改造

combat30 的目标是严格限制特定攻击更新/检测的采样频率，它不自动修正猎人前一帧姿态的差异。

- 移除临时改写全局 `SYS_STEP` 的逻辑。定位攻击倒计时实际消费 step 的加载指令，通过 SVC 仅向该次计算的寄存器提供 0 或 2；核验函数内所有 step 消费点，不能只替换其中一次读取。
- 非采样更新仍运行必要的取消/生命周期逻辑。原有 `AT_HIT_MARK=0xFF` 的目的必须在相应寄存器生产点或控制流处实现，不能直接写该字节。
- `isActive` 门控限制到已确认的 sHitMgr 调用路径；调用来源来自真实执行位置，不能仅信任任意 SVC 号。其他调用者继续获得原始语义。
- 每个攻击的相位要跟真实游戏更新绑定，防止同帧多次调用累计多次。怪物与猎人的动作生成相位分别核验。
- 在“动作开头、延迟开窗的大剑型攻击”中验证姿态弧段；仅证明每秒 Tick 次数是 30，不足以证明命中位置正确。

## 5. 贯通弹、推挤与怪物动作

### 贯通弹 W04/W10

保留当前算法已经覆盖的三部分：W04 命中停顿的总时长为 2 个 60 Hz 时间单位；停顿时飞行 age 与位移一起停止；会心距离使用相应 30 FPS 更新末端的 age。W10 还需要保持减速起点和后续命中等待的时间一致。

为了去掉 post 回写，应分别挂钩原有位移计算、age 更新，以及用于计算伤害/会心距离的 age 加载。修正输出寄存器，继续执行游戏原有 store；会心距离只替换本次判断用的 age 寄存器值，不全局篡改 age 再恢复。不能只在整个 shell update 开始时缩短 step，因为重装、减速和停顿并不共用同一个时间语义。

### 身体推挤

采用上游的基本行为：每次游戏更新都执行原有 clear，仅在 30 Hz 采样更新执行碰撞推挤计算。定位 clear 结束后的分支点，非采样时直接跳到真实函数尾部，保持原有栈帧与返回路径。

当前额外的平滑切片暂不作为标准行为。它会在非采样更新重新施加位移，可能再次改变翻滚轨迹，应独立对比“总位移、落点、每次推进的时间”，再决定是否保留。单纯将每次推力乘 `step/2` 不能保证与原生 30 FPS 相同，因为每次采样时的重叠几何已经不同。

### 怪物跳跃、转向和计时

当前分支已有相关模块，保留数学模型并改成寄存器输出。以跳跃为例，令 `s=step/2`：

```text
pos' = pos + s*vel + s*(s-1)/2*acc + s*(s-1)*(s-2)/6*jerk
vel' = vel + s*acc + s*(s-1)/2*jerk
acc' = acc + s*jerk
```

这些是离散 30 Hz 序列的分数步推进，不能替换成普通的 `pos += vel*s` 后就认为弹道一致。对当前 CRO 中直接覆盖 `VSTR` 的位置，应把挂钩移到其前方最后一条生产输出值的算术指令，保留原有 store。轴顺序、读取旧值的顺序和 VFP 副作用需要按反汇编核对。

尾槌龙的错误除法需要对商乘 `(step/2)^2`，不是仅乘一次 `step/2`；霸龙按更新次数转向的情况则乘一次。整数截断残差保留在宿主侧时，要同时解决对象复用和读档后的恢复。

### 新增奇怪龙 `poslock`

上游原因：位置 hold 被写为 1 个 60 Hz 时间单位。当实际更新不足 1 时，这个 hold 会跨过本次更新，吞掉下一次本应开始的根位移，导致贴墙距离不足。

纯计算核心：

```cpp
inline float ComputePositionHold(float system_step, float entity_step) {
    if (std::isfinite(system_step) && std::isfinite(entity_step) &&
        system_step > 0.0f && system_step < 1.0f &&
        entity_step > 0.0f && entity_step < 1.0f) {
        return entity_step;
    }
    return 1.0f;
}
```

在 MHXX 对应函数的“产生 1.0f 常量”指令处覆写寄存器值，保留原有 hold 字段的 store。30/60 FPS 保持原值，高于 60 FPS 才使用实体实际 step。不要按屏幕显示 FPS 或 CPU 时钟百分比推算。

**Switch 的 `FN_HOLD=0x2C0644`、`EN_HOLD=0x13A0` 不能用于 3DS。** 当前仓库没有提供对应 MHXX 地址；必须从 `roEm003` 贴墙动作向下追踪根位移 hold 的调用与 store，并验证实体布局。未核验前，该功能不登记、不启用。

## 6. 挂钩表、缓存与存档兼容

现有分支定义的定位起点如下。本轮未使用 MHXX `code.bin` 独立重新反汇编这些地址；它们是现有实现的依据，不是本轮新增验证结果。

| 用途 | 当前分支地址 / 字段 |
| --- | --- |
| 通用攻击 update / isActive | `0x0099BFDC` / `0x00AF03D0` |
| sHitMgr 已限定的返回地址 | `0x00A1160C` / `0x00A11A20` |
| W04 / W10 update | `0x00500270` / `0x0050A92C` |
| sHitPush update / clear | `0x009C9E00` / `0x009C7620` |
| 系统指针 / step | `G_SYS=0x00D4BD4C` / `SYS_STEP=0x5C` |
| 攻击 delay / open | `AT_DELAY=0x5C` / `AT_OPEN=0x60` |
| 动作帧 / 动作速度 | `OWN_MFRAME=0x298` / `OWN_SPEED=0x2A4` |
| 虚拟跳板区 | 当前 `0x000F0000..0x000F009C` |

实现安排：

1. 使用 `ReadCode` 的取指覆盖。普通 `MemoryRead32` 继续返回真实客机内容；不把跳板映射到页表，不写 `.text` 洞区。
2. 每项挂钩保存地址、原始指令、相关上下文签名、寄存器和真实恢复地址。按功能组验证；一个可选新挂钩不匹配时，只禁用对应功能，不让所有修复一同失效。
3. SVC 处理器只替代已核验的单条寄存器生产指令。正常完成时恢复到真实 PC；明确保留 CPSR、FPSCR 及无关寄存器的语义。VFP NaN、舍入和异常行为需要单独验证，不能假定宿主 float 与 ARM VFP 总是相同。
4. 原有入口包装器逐项拆除，去掉额外客机栈写入和跨函数的虚拟 LR。虚拟跳板如仍使用，仅作短暂取指执行，必须解决存档/线程切换时的 PC 暴露问题。
5. CRO 加载、卸载、3GX 修改挂钩处代码时更新登记，并使所有 CPU 核相关翻译缓存失效。修改正在执行的块时由 CPU 线程安全停止后切换，避免登记表与缓存使用不同版本。
6. 不修改 `CoreTiming`、`GPU`、`LDR::RO`、`ARM_Interface`、`Core::System` 等类的 Boost 序列化字段顺序或版本。既有读档后重新登记 CRO、清指令缓存流程可以保留。

**存档风险必须显式处理：** 不新增 `serialize()` 字段只证明没有直接改变归档布局。若保存时 PC/LR 位于 `0x000F0000+`，原版 2104 没有对应代码，仍不能恢复；若宿主里的 attack phase、shell hold 或 push 残差丢失，读档后的行为也可能改变。

优先采用单点、无额外栈帧的 SVC，原有游戏字段承担持久状态，宿主只保留可重新构造的缓存。确实需要跨更新宿主状态的功能，必须给出从客机字段/计数器重建的办法并测试；无法精确重建时，不能宣称该功能已满足 100% 即时存档兼容。不得通过添加 Boost 字段来解决。

## 7. 实施顺序与验收

建议按以下顺序落地到 `2104-mhxx-60fps`，避免在原始 2104 上重复移植已有模块：

1. 用用户自有的 MHXX v1.4.0 二进制定位攻击初始化、各 step 消费点、原有 store 前生产指令及 `poslock`，记录原始指令和附近签名。
2. 抽取并测试窗口/hold 纯函数；接入最新三分支窗口补偿，明确标准与实验模式互斥。
3. 把攻击、shell、推挤及其余已有模块逐项改为只读内存与寄存器输出；移除 post 数据回写和额外客机栈帧。
4. 补齐 `poslock`，按模块验证签名、禁用开关、CRO 卸载与读档重建。
5. 完成行为、零直接写入、跨版本即时存档验证后，再发布可执行文件。

需要的验证不是只检查 FPS 数字：

| 验证项 | 应观察的结果 |
| --- | --- |
| 30、60、90、120、144、240 FPS 及变化的 step | 原生步长旁路；时间总量与采样相位合理，不能按帧数简单轮流跳帧 |
| 烬灭刃黑尾 `7:247`、镜花水月、太刀连段、大剑蓄力 | 记录首末检测时间和攻击形状，复核命中部位与弧段；Switch action ID 先映射到 MHXX |
| 贯通弹与贯通箭 | 固定怪物尺寸、射角、距离，记录每次命中、停顿总时长、age 和会心倍率 |
| 推挤与翻滚 | 记录总推挤、每次施加时刻和最终落点，比较平滑开启/关闭；覆盖玩家互推、怪物互推、随从 |
| 奇怪龙贴墙 | 跳向墙后的根位移、hold 结束点及持续贴墙时间；兼测天花板动作 |
| 只读挂钩 | 调用 SVC 前后客机内存完全相同；执行原有 store 后只发生预期游戏数据更新；代码与洞区字节始终不变 |
| 即时存档 | 原版 2104 → 修改版、修改版 → 原版；覆盖攻击窗口中、弹丸停顿中、CRO 已加载、线程切换；检查所有线程上下文的 PC/LR |

单元测试应增加到 `src/tests/core/mhxx_fps_fixes.cpp` 或独立数学测试文件，实际执行 Dynarmic/DynCom 的短指令序列，验证“覆盖算术 → 原有 store → 真实恢复地址”，不能只 mock 一次 SVC 并直接断言它自己的公式。

Release 构建使用仓库现有 `build/`：

```powershell
cmake --build build --config Release --target tests citra citra-qt --parallel
if ($LASTEXITCODE -ne 0) { throw 'Release build failed' }
& .\build\bin\Release\tests.exe 'MhxxFpsFixes*'
if ($LASTEXITCODE -ne 0) { throw 'MHXX tests failed' }
```

每次 Release 构建完成后，按 `git rev-parse --short HEAD` 归档。未提交工作区使用 `build/bin/<短ID>-dirty/`，提交后使用新的短 ID。复制 `citra-qt.exe`、`citra.exe`、`tests.exe`、全部运行时 DLL、`qt.conf`、`plugins/`，不包含 PDB。本轮仅编写方案，没有构建或生成模拟器二进制。

本轮已离线核对上表的 5 组攻击窗口计算示例，并检查位置 hold 在 30/60 FPS、高帧率和无效输入时的返回值。它们只能证明方案示例的数学计算一致，不能替代 MHXX 指令序列、命中行为或即时存档的验证。
