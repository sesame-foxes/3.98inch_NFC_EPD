#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_EPD_PACKETS 480

// D3 pacing: 权威实现（qpoll-lite / eink-qpoll-flash PanelProtocol.java）在分包之间
// 只依赖屏幕自己的 ISO-DEP 应答做节流，不插长暂停。这里保留毫秒级间隔用于无源屏储能。
// 【块间隙 · 2026-12-11 02:4x 定量结论】
// monitor_log9/10 给出两组"间隙 vs 传图坚持包数"的实测：
//   间隙 150ms -> 第 16 包复位（连续工作约 3.3s）
//   间隙 400ms -> 第 23 包复位（连续工作约 10.5s）
// 设每块屏幕写入耗能相当于 E_w 秒采集量、采集功率 P_h，按"净亏空累计到储能上限即复位"守恒：
//   16·(E_w − 0.15·P_h) = 23·(E_w − 0.40·P_h)  =>  E_w ≈ 0.97·P_h
// 即【每个块需要约 1 秒纯载波才刚好收回写入耗能】。低于此阈值卡内储能持续净流出，
// 传到固定包数必然失步；高于此阈值则可一直充上去。
// 正常包应答实测只需 55ms，所以这几秒几乎全是给卡充电，不是等它处理。
//
// 【2026-12-11 03:0x 第三次实测修正】monitor_log11 在 2000ms 间隙下一路跑到 30/56
// （前 30 包零 WARN，最后是被串口重连复位打断，属外部干扰而非卡片问题），
// 而 1000ms 时只能到 19/56 —— 说明 1000ms 仍在阈值附近、1000 与 2000 之间跨越了临界点。
// 因此基线直接取实测有效的 2000ms，失步时再自适应翻倍到 4000ms。
// 代价：56 包 × (55ms 应答 + 2000ms 充电) ≈ 115 秒。先保证能刷上，再谈提速。
// 【2026-12-11 05:2x 提速 · 2000 -> 1000】
// 先把时间账摊开（monitor_test10.txt 实测）：
//   单包应答 avg=54ms max=67ms，而 56 个包【每一个都是块末包】(sub恒为0)，
//   所以 2000ms 间隙被执行了 56 次 = 112 秒，占 Stage 4 总时长(≈169s)的三分之二。
// 也就是说屏幕 54 毫秒就把 2000 字节解压写完了，剩下 1.95 秒纯粹是给它充电。
//
// 历史锚点（旧代码、整幅重传时代测的，失步=灾难，所以当时必须保守）：
//   150ms -> 第 16 包失步 ; 400ms -> 第 23 包 ; 1000ms -> 第 19 包 ; 2000ms -> 30+ 包
// 现在有断点续传，且【1 包 = 1 块】，失步后 resume_rewind_to_block_start 只回退 1 包，
// 代价从"整幅重传 2 分钟"降到"重传 1 包 + 一次会话重建(≈3.5s)"。失步因此不再是灾难，
// 而是可以拿来换时间的筹码。
// 取 1000ms（有实测锚点，不踩未知），预估 56×1.07 + 3×3.5 ≈ 70 秒，比现在少约 60%。
// 下一轮若仍稳定跑完、失步次数 ≤3，再降到 700ms；若帧缓存出现错位/花屏则回 1500ms。
#define EPD_D3_SUBPACKET_GAP_MS 12
#define EPD_D3_BLOCK_GAP_MS     1000

// 【已废弃 · 2026-12-11 03:0x 实测证伪】块间 DE 就绪门控。
// 02:3x 曾把固定盲等改成"块末轮询 CMD_DE，报 IDLE 就立刻发下一块，间隙自适应"，
// 理由是"屏幕 55ms 就能应答，白等 2 秒太浪费"。
// 实测（monitor_test1.txt）证明这条路是错的：传图阶段屏幕对 DE 【完全不答】——
// 每次块末 10~15 个 6 字节 DE 帧全部 irq=0x4006（RX 位没置），紧接着的 D3 也必然
// TIMEOUT，会话当场判死；原本能跑 12~16 包的链路被压到 1~3 块就断。
// 屏幕上电到 D4 提交之间，状态机只认 D3 续包，DE 是野命令；DE 只在刷新推进阶段有意义。
// 结论：块间只能用固定充电间隙 EPD_D3_BLOCK_GAP_MS，禁止任何查询式门控。
// #define EPD_BLOCK_READY_MAX_MS   2500
// #define EPD_BLOCK_READY_POLL_MS  100
// #define EPD_BLOCK_READY_DE_TO_MS 400

// 【已废弃】周期性 500ms 纯载波回血：
// 实测 A0 屏在第 32 包回血后立刻 rx_len=0(TIMEOUT) 且块号停摆（AGC 正常，非欠压），
// 说明屏幕在无调制间隙超过 FWT 后已丢弃 ISO-DEP 接收状态。
// 储能由毫秒级分包间隔已足够，故彻底移除（不要再打开）。
// #define EPD_RECHARGE_EVERY_N 32
// #define EPD_RECHARGE_MS      500

// D4 上电等待（屏幕内部高压泵预充脉宽，单位 100ms），合法范围 100~12700ms。
//
// 【2026-12-11 06:3x 2000 -> 500，依据参考实现的常量而非推测】
// 参考实现 epd_protocol.py 里写死的是：
//     REFRESH = bytes.fromhex('F0D4858000')
// 即 0x85 = 0x80 | 5 -> power_on_delay = 500ms。它注释里说的是
// "D4 P1: skip detection (bit 7), NFC power-on delay (100 ms units)"，
// 并且这是【已验证能刷成功】的那组字节。我们之前用 2000ms（0x94）只是"能受理"，
// 从来没验证到"能刷完"，而 2000ms 意味着屏幕要多做 1.5 秒的 NFC 上电准备，
// 这 1.5 秒里它仍在被我们的调制干扰 —— 与"闪一下就停"的形态吻合。
// 现在逐字节对齐成功实现：F0 D4 85 80 00。
// 【2026-12-11 06:5x 回退 500 -> 2000】
// 上一轮我按 gitee 项目 epd_protocol.py 里的常量 REFRESH='F0D4858000' 把 power 改成 500ms，
// 但那是该项目的模块级常量；它真正执行刷新的 epd_writer.py 走的是
//   build_refresh_command(job.power_on_delay_ms)，WriteJob 默认 power_on_delay_ms=2000
// 也就是实际发出去的是 0x94（2000ms），不是 0x85。
// 再加上 D4U 项目 web/src/core/epd/commands.ts 里华为屏常量 HUAWEI_REFRESH='F0D4948000'
// 同样是 0x94 —— 两个独立实现的实际刷新报文都是 F0 D4 94 80 00。
// 因此回到 2000ms，与两份实测能刷出画面的实现逐字节一致。
// （500ms 那轮实测也能拿到 9000，说明 power 既不是拦路石、也不该被当成变量再动。）
#define EPD_D4_POWER_MS 2000

// D4 之前的纯载波"回血"时长（保持射频场、不调制，只给无源屏充储能电容）。
// 【2026-12-11 05:0x】2000 -> 8000。这是本轮唯一被改的"能量类"变量。
// 依据 monitor_test9.txt：D4 发出 -> 屏幕回 S(WTX) -> 之后 10 秒满窗口零帧，
// 且 AGC 全程 195~199 几乎不动（没有大电流动作 = 预充没起来）；随后 Recover 又能
// 重新寻卡成功（说明它掉电复位过）。整条证据链指向：高压泵起振那一瞬间把储能
// 抽干，3.3V 母线塌陷，MCU 复位，射频消失，帧缓存 105KB 一并丢失 -> 画面当然不变。
// 参考实现的 pre_refresh_wait=0 是给耦合良好的屏用的；A0 这类弱耦合屏只能靠时间换能量。
//
// 【2026-12-11 06:3x 20000 -> 1500，并推翻前面所有"加时间换能量"的思路】
// 用户明确：这块屏本身就是无源屏、用手机可以正常刷，所以"能量不足"不是死结，
// 参考项目也不是靠额外供电才成功的。既然手机和参考实现都能刷，差异只可能来自
// 【我们多做了哪些动作】，而不是"给得不够"。
// 参考实现 pre_refresh_wait 默认 0，即 D4 紧接 D3 结束发出。
// 这里只留 1500ms 作为传输收尾的余量，不再靠长时间保场去赌储能。
#define EPD_PRE_D4_CARRIER_MS 1500

// D4 等最终响应的额外预算（屏幕一声不吭时用）。
// 【2026-12-11 04:2x】S(WTX) 之后的等待由传输层按 WTXM 给的窗口(1.5~8s)控制，
// 这里只兜底"屏幕从头到尾不回一帧"的情况：power + 8000 ≈ 10s。
#define EPD_D4_TIMEOUT_EXTRA_MS 8000

// D4 之后的刷新等待时长与方式。
//
// 【2026-12-11 03:1x 对齐权威实现，推翻"纯载波静默护航"】
// 对照 eink-qpoll-flash 的 PanelProtocol.write()：D4 之后它【立刻开始持续发 CMD_DE】，
// 间隔 pollMs（0~500ms，默认量级 300ms），最长等 90 秒，判据是
//   「曾观察到 BUSY，且随后连续 3 次 IDLE」才算真正刷完。
// 本工程此前自创的"纯载波静默 30 秒、零查询"没有任何依据，且屏幕在静默窗口里
// 等不到主机指令时可能根本不起刷——这正是"A1 能刷、A0 刷不动"最合理的解释方向。
// 因此纯载波阶段彻底取消（=0），改为全程 DE 闭环轮询。
// 注意：屏幕刷新期间 DE 是必须应答的，权威实现对该查询用 requireOk 语义。
#define EPD_ESCORT_HOLD_SECONDS          300  // 【05:1x】90 -> 300：无源屏一次电泳刷新可能远超 90s
#define EPD_ESCORT_PURE_CARRIER_SECONDS  0    // 已废弃：不再静默等，改为持续 DE 轮询
#define EPD_ESCORT_POLL_MS               2000 // 【05:1x】300 -> 2000：DE 太密可能打扰屏幕自身的刷新时序
#define EPD_ESCORT_IDLE_CONFIRM          3    // 连续 N 次 IDLE 才认定完成

// DE 单次查询超时：必须大于 ATS 给出的 FWT（实测 309ms），否则"活着但慢半拍"也会被
// 当成无应答。1000ms 足够容纳 FWT + 屏幕处理，又不会让每次轮询拖太久。
#define EPD_DE_POLL_TO_MS                1000
// 【2026-12-11 03:4x】DE 连续无应答的容忍时长。
// 旧规则是"连续 5 次无应答就判会话死亡"（约 9 秒）——这条规则会误杀正在预充的屏：
// 屏幕从收下 D4 到高压泵起振之间本来就可能长时间不应答任何 APDU。
// 改为按时间累计：静默时长超过上限才判死，期间只要恢复应答就继续等。
// 【2026-12-11 05:0x】30s -> 60s：test7/test9 两次都是 D4 后 31s 判死，
// 恰好卡在旧上限上。若屏幕真在刷（一次电泳刷新 15~25s 很常见），这个上限会亲手掐死它。
// 【2026-12-11 05:1x】60s -> 300s。test10 的形态是"D4 前 DE 能答 BUSY，D4 后 62 秒零应答"。
// 如果屏幕真的在刷，60 秒对无源屏完全可能不够（一次电泳刷新 1~5 分钟都正常）；
// 如果它没在刷，多等也不会更糟 —— 反正场本来就要保持。判死交给整个 hold 上限。
#define EPD_DE_SILENCE_MAX_MS            300000

// 整个流程开始前的"冷复位"关场时长。
// 【2026-12-11 06:3x 5000 -> 500】
// 当初拉到 5 秒，是为了清掉"上一轮残留的 BUSY 刷新任务"。
// 但对照参考实现后已确认：parse_refresh_status 的 01 = "未完成"，屏幕刚上电本来就该是 01，
// 那是常态而不是残留，所以这个 5 秒冷复位从未真正解决过任何问题。
// 反而它会让屏幕每次都以"彻底断电"的最冷状态开始一轮刷图 —— 手机刷图前不会有这个动作。
// 这里缩到 500ms，只保留"确保场上没有残留会话"的最小语义。
#define EPD_PRE_FLOW_RESET_MS 500

// D4 发出后的纯载波静默期（不发送任何 APDU）。
// 屏幕收到 D4 就回 S(WTX) 申请延时，接着进入预充（power 字节 = 2000ms），
// 这段时间任何 I-block（包括 DE）都可能被它判为"主机在插队"。给 4 倍预充时长。
#define EPD_POST_D4_CARRIER_MS 8000

// 【2026-12-11 05:2x】D4 应答"本地解调失败"时的观察模式。
// 现场形态：D4 发出后 RX 位确实置上了，但 PN5180 报 RX_PROTOCOL_ERROR 且收到字节数 0
// （rx_status=0x00052000），即屏幕回了东西、我们一个字节都没解出来。
// 此时"D4 到底成没成"是【未知】，不是失败。用短档观察 DE 就能把未知变成已知：
//   DE 01 -> 00 = 刷新真的走完
//   DE 恒为 01 = D4 没被受理
//   DE 全程无应答 = 屏幕 D4 后掉电复位（硬伤）
// 载波只需覆盖预充即可，不必给 4 倍；观察 60 秒也足够判定，不必耗 5 分钟。
#define EPD_D4_UNKNOWN_CARRIER_MS        3000
#define EPD_D4_UNKNOWN_OBSERVE_SECONDS   60

// 【2026-12-11 05:4x 架构修正】刷新确认改成"静默 → 重激活 → 查 DE"三段式。
//
// 依据：对照 huawei-epd-pn532 的 epd_writer.py，它在 D4 的 exchange 内部就直接等到
// 9000（refresh_timeout_s=60 是整个 exchange 的总预算），【从不】事后轮询一个可能已死的会话。
//
// 现场形态（monitor_test12.txt）：D4 前 DE 三次都答 01，D4 后 irq=0x00004006（RX 位完全
// 不置，屏幕连波形都没发），连续 300 秒零应答，而 AGC 稳定在 193~197（没有抽电）。
// 这不是"掉电复位"——复位后它会重新上电、回到 IDLE、可以重新寻卡（历史日志里 Recover
// 多次成功即证明）。最合理的解释是屏幕 D4 后【退出/重启了 ISO-DEP 会话】，
// 而我们一直对着一个已失效的会话连发 APDU，必然全空。
//
// 因此：先给足纯载波让它自主刷完，再周期性"关场重开 + 重新 RATS"回到会话里查 DE。
#define EPD_REFRESH_QUIET_SECONDS        60   // 首轮纯载波静默：完全不打扰，最可能刷完
#define EPD_REFRESH_QUIET_STEP_SECONDS   45   // 后续每轮静默
#define EPD_REFRESH_VERIFY_ROUNDS        4    // 最多重激活查证轮数（约 60+45*3 ≈ 195s）

// 【2026-12-11 06:0x】D4 明确回 9000 时的等待方式 —— 与上面三段式【完全不同】。
//
// test14 现场：D4 终于在 S(WTX)x25 之后回了 `02 90 00`，屏幕当场受理并进入预充。
// 随后 Stage 6 用的是"静默 60s -> 关场重开 -> 重新 RATS -> 查 3 次 DE"，
// 4 轮下来 DE 24 次全部 01（BUSY），从未出现 00；而 AGC 全程 195~197 几乎不动。
//
// 问题不在屏幕，在于这段流程本身对无源屏是有害的：
//   1) D4 回 9000 = 会话【此刻是活的】（DE 能应答就是铁证）。此时关场重开会销毁
//      会话，屏幕跟着掉电，正在进行的电泳刷新被强行打断 —— 这正好解释了用户看到的
//      "屏幕一瞬间有反应"，也就是刚起振就被掐掉。
//   2) 静默 60 秒期间不发任何帧，屏幕既拿不到主机心跳、也拿不到任何指令，
//      部分固件会把"主机消失"当作中止条件。
//
// 参考实现 epd_writer.py 在 D4 成功后【就在同一个会话上】每 500ms 连查
// refresh_status，直到 00，中途从不关场、从不重建。
//
// 【2026-12-11 06:3x 500ms 密集轮询 -> 60s 才探一次，纯保场为主】
//
// 现场事实（两轮互证）：
//   ① test14：D4 回 9000 之后，用户看到屏幕【闪了一下】—— 电泳真的动了。
//      但那一轮 60 秒后关场重开，共 4 次，最后 DE 全程 01。
//   ② test15：D4 回 9000 后 500ms 密集连查 240 秒，87 次查询【全部】零应答，
//      全部 irq=0x00004006（RX 位不置 = 屏幕连波形都没发）。
//
// "闪一下就停" + "密集查询零应答" 合起来只指向一件事：
//   屏幕正在刷新的那段时间里，【任何主机发射都会打断它】。
//   它关掉 NFC 前端并不是因为没电（闪那一下就是电泳在动），而是为了让取电电路
//   不被我们发射时的载波调制干扰 —— 我们每发一帧，场上就多一次调制，
//   它内部的高压泵时序就被打断一次，于是刷新永远走不到头。
//
// 参考实现能 500ms 连查，是因为它的主机在刷新期间【不发射】
// （PN532 在无数据时只维持未调制载波）。而我们的 DE 查询是实打实的发射。
//
// 所以：把 D4 之后的发射次数压到极限 —— 静默 60 秒保场，才探 1 次。
// 360 秒内总共只探 6 次，其余时间场上只有未调制载波，屏幕可以安静地刷完。
// 预算 240 -> 360 秒：整屏电泳 1~5 分钟都正常，2 分钟上限本身就可能是误杀。
// 【2026-12-11 06:4x 再收一档】360 秒 -> 90 秒，60s 间隔 -> 30s 间隔。
// 依据是 test16 实测：探活 #1 @60s、#2 @122s、#3 @185s 全部零应答（irq=0x4006），
// 而且这三轮里 AGC 一直 193~197 —— 屏幕在 D4 之后两三分钟内既不应答、也不抽大电流，
// 再等下去拿不到任何新信息。真正有信息量的窗口是 D4 之后那几秒（见 Stage 5.1），
// 所以把长尾砍掉，把时间预算让给"闪屏瞬间"的细粒度采样。
#define EPD_D4_OK_POLL_MS                30000 // 探活间隔：纯保场为主，30s 才打扰一次
#define EPD_D4_OK_POLL_SECONDS           90    // 同会话探活总预算（不打断会话）

typedef struct {
    uint8_t block;
    uint8_t subpacket;
    bool last_in_block;
    uint16_t len;
    uint8_t inf[260];
} epd_packet_t;

typedef struct {
    uint8_t uid[8];
    uint8_t a0_geom[7];
    uint8_t a1_scan[7];
    bool top_down;
    // D1 里另外三个字段。字段布局来自 huawei-epd-pn532 的 parse_device_info()：
    //   A0[3:5]=height(BE)  A0[5:7]=width(BE)  B1=colors  B2=firmware  C0[3]=压缩开关
    // 【重要】这批 3.98" 屏自报的是 552×1536 / 2 色（官方式修正：按 552×768 / 4 色处理），
    // A1 与 A0 两块屏实测 48 字节 TLV 完全一致。所以这些字段【只能打印，不能拿来做分支】，
    // 尤其不能用来区分 A0/A1——身份层根本区分不出来（连 UID 都是同一个 FE F0 72 1E）。
    uint16_t d1_width;
    uint16_t d1_height;
    uint8_t  d1_colors;
    uint8_t  d1_firmware;
    bool     d1_compression;
    // 自报几何是否为"552×1536 + 2 色"这一官方等价形式（105984 字节总量相同）。
    bool     geom_alias_1536;
} epd_panel_info_t;

// Optional progress callback during electrophoretic refresh escort
typedef void (*epd_escort_cb_t)(int current_sec, int total_sec, uint16_t agc, bool settling);

// EPD Protocol APIs (Ported & refined from QPoll Lite PanelProtocol.java)
bool epd_read_identity(epd_panel_info_t *info);
bool epd_authenticate(void);
bool epd_transfer_packets(const epd_packet_t *packets, int count);
// D4 只发一次。返回：1=9000 已确认启动, 2=已被受理(WTX/6986)待 DE 确认,
// 3=未收到可解析应答(结果未知，禁判死，必须由 DE 反推), 0=屏幕明确拒绝
int epd_trigger_refresh(uint16_t power_ms, bool official_check);
bool epd_query_de(uint8_t *status);      // DE 忙状态查询：true=响应有效, status 1=忙 0=空闲
// 带超时的 DE 查询：块间"就绪门控"用短超时（400ms），避免屏幕忙不应答时白等 1.5s×N 次
bool epd_query_de_to(uint8_t *status, uint32_t timeout_ms);
// 本次流程中是否曾观察到屏幕报告 BUSY（由护航/DE 轮询期间记录）。
// 上层用它判断"忙→空闲"这个转换是否真的发生过，避免重复从零计数导致误判未确认。
bool epd_refresh_was_busy(void);
bool epd_hold_and_keepalive(int hold_seconds);
bool epd_hold_and_keepalive_cb(int hold_seconds, epd_escort_cb_t cb);
void epd_safe_shutdown(void);

#ifdef __cplusplus
}
#endif
