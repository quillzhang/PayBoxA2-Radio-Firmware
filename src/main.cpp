#include "lgfx.h"
#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <Audio.h>
#include <driver/i2s.h>
#include "esp_system.h"
#include "esp32/rom/rtc.h"
#include <OneButton.h>
#include <vector>

#define FONT16 &fonts::efontCN_16
#define FONT24B &fonts::efontCN_24_b
// v13.6：音源彻底弃用蜻蜓（qtfm 全系实测 1~10KB/s，喂不饱任何码率），改用 AsiaFM 系
// Icecast 快源（实测 15~89KB/s）。完整 URL 直接写在台单里，见 radios[]。
// ====== v9 行为约定 ======
// 1) 电台不设超时、不自动换台：选中哪个台就一直等它出声；连接失败/库报致命错误时，
//    按 RETRY_SAME_MS 间隔无限重试同一个台（每次请求源站都会重新分配慢/快响应）。
//    换台只由按键触发（"换台成功滴一声"也以手动换台为前提）。
#define RETRY_SAME_MS 3000
// 2) 音量只淡入不淡出：每次连接成功后，硬件音量在 FADEIN_MS 内从 0 线性升到目标值；
//    暂停/切台不做任何淡出。用户一旦按音量键，立即终止淡入并接管为指定音量。
#define FADEIN_MS 1500
// 3) 默认音量 10%（v13.3）：本音频库音量刻度为 0..21（平方响度曲线），10% 刻度≈第 2 级。
//    嫌轻可长按 ADD 调大（长按松开后才生效）。
#define VOLUME_MAX_STEP 21
#define DEFAULT_VOLUME_PERCENT 10
#define DEFAULT_VOLUME_STEP ((VOLUME_MAX_STEP * DEFAULT_VOLUME_PERCENT + 50) / 100)

// ====== v11 输出静音闸门（消除"突然大声呲啦"的爆音）======
// 现象：换台/重连/暂停/断流时会突然"呲啦"一声巨响。
// 可能来源（都靠"先静音、确认真实音频后再出声"来兜住）：
//   a) 解码错位（例如 chunked 分帧 + ICY 元数据没对齐）送出的满幅垃圾数据；
//   b) 库在换流/改采样率时 I2S 时钟切换的瞬态；
//   c) 功放在 I2S 还没有有效数据时就被使能（开机/切台瞬间）。
//   注：库的 I2S 配置里 tx_desc_auto_clear=true，DMA 空了会自动清零，不会重复最后一段缓冲。
// 做法：
//   1) 切台/发起连接/暂停/停止/断流时立刻静音：关功放 + 输出增益 3ms 内淡出（不硬切）；
//   2) 只有连续 GATE_VALID_MS 收到"有效样本"（非数字静音、未削波）才判定真的出声，
//      随后开功放 + 输出增益 GATE_FADEIN_MS 淡入；
//   3) 出声后若连续 GATE_CLIP_MS 检测到削波（数据错位/垃圾），立刻再次静音并计数，屏幕告警；
//   4) 库停止写 I2S 超过 GATE_STALL_MS（回调帧数不再增长）同样静音。
#define GATE_VALID_MS 20
#define GATE_FADEIN_MS 40
#define GATE_FADEOUT_MS 3
#define GATE_CLIP_MS 10
#define GATE_STALL_MS 500
// v13.1：源站 CDN 边缘节点速率不稳（实测有的台只有 1.3KB/s，而 64k 需要 8KB/s），
// 这时库会把输入缓冲停在 ~1.4KB（不够一帧）且之后既不重连也不解码，永久"等出声"。
// 超过 STALL_RECONNECT_MS 既没有新帧也没有新数据到达才同台重连（不换台）。
// v13.4：从 8s 放宽到 18s —— 源站本来就是攒一波发一波，偶尔 3~6s 没有新字节很正常，
// 加上 40KB 缓冲，8s 阈值会把还能自己恢复的流误杀。
#define STALL_RECONNECT_MS 18000
#define GATE_CLIP_LEVEL 32000  // 峰值达到此值视为削波/垃圾数据
#define GATE_MIN_LEVEL 4        // 峰值低于此值视为数字静音（库音量为 0 或淡入初期）
// 音频任务超过这么久没有运转（库卡死、DNS 异常长阻塞等极端情况），重启自愈，避免整机变砖。
// 取 30 秒：要明显宽于单次 TCP/DNS 连接的最坏耗时，防止弱网下误重启。
#define TASK_WATCHDOG_MS 30000
// 运行中 WiFi 掉线后，两次主动 reconnect 的间隔
#define WIFI_RETRY_MS 5000
// 固件版本：开机会通过串口和心跳打印，用来确认设备上跑的确实是新固件
#ifdef ALT_MP3_SOURCES
#define FW_VERSION "v13.24-mp3"
#else
#define FW_VERSION "v13.24-smooth"
#endif

// ====== 方案 2 · 蜜桃汽水配色（RGB565）======
static inline uint16_t C565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
#define C_BG    C565(0x2B, 0x16, 0x33)  // 深梅紫底
#define C_CARD  C565(0x4A, 0x20, 0x48)  // 电台卡
#define C_BADGE C565(0xFB, 0x71, 0x85)  // 序号徽章
#define C_NAME  C565(0xFF, 0xF1, 0xF2)  // 台名/序号
#define C_DATE  C565(0xFF, 0xE4, 0xE6)  // 日期
#define C_TIME  C565(0xFF, 0xF1, 0xF2)  // 时间
#define C_MUTED C565(0xD8, 0xA7, 0xC8)  // 弱化文字
#define C_DOT   C565(0xFD, 0xE0, 0x47)  // 呼吸点/峰值
#define C_VOL   C565(0xF4, 0x72, 0xB6)  // 音量格
#define C_VOLBG C565(0x5E, 0x30, 0x5C)  // 音量暗格
#define C_LED   0xFB7185                // 电源灯常亮蜜桃粉

typedef struct {
  u32_t id;
  String name;
  // v13.5：非空 = 直连固定地址（实测快源，asiafm 系 Icecast，aacp/mp3）；
  // 空 = 用蜻蜓 id 拼 24k 地址（低码率，需求仅 3KB/s，弱网也能连续播）。
  const char *url;  // 未写时由聚合初始化值初始化为 nullptr
} RadioItem;

static const char *WEEK_DAYS[] = {"日", "一", "二", "三", "四", "五", "六"};
long check1s = 0, check60ms = 0, check250ms = 0, check700ms = 0, check1sTime = 0;
char buf[128] = {0};
LGFX tft;
LGFX_Sprite nameSp(&tft), dateSp(&tft), timeSp(&tft), specSp(&tft), volSp(&tft);
Audio audio;
int curIndex = 0;
int curVolume = DEFAULT_VOLUME_STEP;  // 开机默认 10% 刻度（21 级制第 2 级）
bool paused = false;
volatile uint32_t lastSwitchMs = 0;
volatile uint32_t lastSoundMs = 0;  // 最近一次收到非静音音频样本的时刻；0 表示切台后还没出过声
volatile uint32_t lastAttemptMs = 0;  // 最近一次发起连台（或连接建立）的时刻
uint32_t g_sameAttempts = 0;  // 当前台已连续重试的次数（仅用于诊断行/日志）
long volHintMs = 0;

// 音量淡入状态（只允许音频任务在 audioTask 里写硬件音量；loop 侧可请求中止）
volatile bool g_fadeActive = false;
volatile uint32_t g_fadeStartMs = 0;
volatile uint8_t g_fadeTarget = DEFAULT_VOLUME_STEP;
// v13.22：撤销 v13.17~v13.21 的"切段软静音+等样本+15ms 淡入"。
// 切段爆音根因（同采样率重复重配 I2S）已在 v13.20 库补丁消除，人为把新段开头压成
// 0 音量再淡入反而每段制造一次音量塌陷（约 6~7 秒一次的明显顿挫）。
// v13.23：换台提示音相关代码已按用户要求整体移除（一切为了流畅）。

// 屏幕诊断行的临时事件（跳台/重连/首次出声），4 秒内覆盖常规指标显示
char g_diagEvent[40] = {0};
volatile uint32_t g_diagEventMs = 0;
void setDiagEvent(const char *msg) {
  if (!msg) return;
  strncpy(g_diagEvent, msg, sizeof(g_diagEvent) - 1);
  g_diagEvent[sizeof(g_diagEvent) - 1] = 0;
  g_diagEventMs = millis();
}

// ====== 音频全部收敛到同一个后台任务独占访问 ======
// connecttohost 会阻塞数秒，放后台任务里就不会卡住按键和界面；更重要的是：
// Audio 库自带递归互斥锁且 loop() 内部也可能重入 connecttohost，跨两个任务同时
// 调用 audio 存在阻塞/死锁窗口。因此主循环和按键回调只发命令、读状态，
// 所有 audio.* 调用只在 audioTask 一个任务里发生。
enum AudioPhase : uint8_t {
  AP_IDLE = 0,        // 尚未放音（含 OTA 停止后）
  AP_CONNECTING = 1,  // 正在 connecttohost 阻塞连接
  AP_RUNNING = 2,     // 连接已建立，正在 loop() 喂数据
  AP_FAILED = 3       // 最近一次 connecttohost 返回失败
};
volatile uint8_t g_audioPhase = AP_IDLE;
volatile uint32_t g_bufFilled = 0;   // 音频输入缓冲字节数，由音频任务刷新（抢跑重连判据）
volatile uint32_t g_reqGen = 0;      // 每次 requestStation +1，用于识别"过期连接"的失败
volatile uint32_t g_failGen = 0;     // 最近一次连接失败对应的请求代号
volatile uint32_t g_fatalGen = 0;    // 最近一次库报致命错误（failed/unsupported）的代号
volatile uint32_t g_activeGen = 0;   // 音频任务当前这条连接使用的代号
volatile uint32_t g_lastTaskMs = 0;  // 音频任务最近一次运转时刻，任务卡死时重启自愈
volatile uint32_t g_failAtMs = 0;    // 最近一次连接失败/致命错误时刻，用于同台退避重试
volatile bool g_otaActive = false;
uint32_t lastWifiTryMs = 0;

// v11 输出闸门状态：音频任务/I2S 回调写，loop 与屏幕只读
volatile bool g_gateOpen = false;     // 已确认真实出声，输出放开
volatile bool g_clipMuted = false;   // 因削波/垃圾数据被静音
volatile bool g_ampOn = false;       // 功放当前是否使能
volatile uint32_t g_clipEvents = 0;  // 累计削波静音次数
volatile uint32_t g_sawFrames = 0;   // I2S 回调累计帧数（判断库是否还在写 I2S）
volatile uint32_t g_peak = 0;        // 最近一帧峰值
// v11.2 远程诊断计数（都通过后台 /status 暴露，方便电脑端直接看设备内部状态）
volatile uint32_t g_connOk = 0;      // connecttohost 成功次数
volatile uint32_t g_connFail = 0;    // connecttohost 失败次数
char g_lastInfo[64] = {0};           // 音频库最近一条事件原文
char g_diagConn[192] = {0};          // 连台失败时裸 socket 自检结果（网关/DNS/外网对照/目标）
volatile uint32_t g_stallReconnects = 0;  // v13.1：因断流卡死而做的同台重连次数
// v11.4：重启原因与启动次数（设备疑似每 6 秒重启一次，用它区分崩溃/看门狗/掉电）
RTC_DATA_ATTR uint32_t g_bootCount = 0;  // 跨重启累计（RTC 慢速内存）
char g_rstReason[16] = {0};
int g_rtcReason = 0;
static const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXT";
    case ESP_RST_SW: return "SW";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    default: return "OTHER";
  }
}
static float s_outGain = 0.0f;       // 输出增益 0..1（淡入/淡出）
static uint32_t s_validRun = 0;      // 连续有效帧数
static uint32_t s_clipRun = 0;       // 连续削波帧数

enum AudioCmdType : uint8_t {
  AC_PLAY = 1,          // value = 台序号（用户换台：响提示音）
  AC_PAUSE_TOGGLE = 2,
  AC_VOLUME = 3,         // value = 音量 0..21
  AC_STOP = 4,
  AC_PLAY_SILENT = 5    // value = 台序号（自动同台重试：不响提示音，避免等待时每 3 秒"滴"一次）
};
static inline bool isPlayCmd(uint8_t t) { return t == AC_PLAY || t == AC_PLAY_SILENT; }
struct AudioCmd {
  uint8_t type;
  int value;
};
QueueHandle_t g_audioQueue = nullptr;
OneButton btnOn, btnAdd, btnMinus, btnRefresh;
OneButton *const kButtons[] = {&btnOn, &btnAdd, &btnMinus, &btnRefresh};

// ====== 频谱：audio_process_i2s 采样 + 16 频带 Goertzel ======
// v13.7：256 点窗（≈5.8ms@44.1k，频率分辨率≈172Hz）替代原 64 点窗——64 点时低频段
// 连一个周期都装不下、16 个频带糊成一片；同时输入做 AGC + dB 映射（见 computeSpectrum），
// 解决"默认音量 10% 时样本幅度只有满幅 1%、频谱柱子基本不动"的问题。
#define SPEC_BARS 16
#define SPEC_N 256
volatile uint16_t specW = 0;
int16_t specRing[SPEC_N] = {0};
float specEnv[SPEC_BARS] = {0};
float specPeak[SPEC_BARS] = {0};
float specFreq[SPEC_BARS] = {0};
const uint16_t SPEC_COLORS[SPEC_BARS] = {
    C565(0xFD, 0xE0, 0x47), C565(0xFD, 0xE0, 0x47), C565(0xFD, 0xE0, 0x47),
    C565(0xFB, 0xBF, 0x24), C565(0xFB, 0xBF, 0x24), C565(0xFB, 0xBF, 0x24),
    C565(0xFB, 0x92, 0x3C), C565(0xFB, 0x92, 0x3C), C565(0xFB, 0x92, 0x3C),
    C565(0xFB, 0x71, 0x85), C565(0xFB, 0x71, 0x85), C565(0xFB, 0x71, 0x85),
    C565(0xF4, 0x72, 0xB6), C565(0xF4, 0x72, 0xB6), C565(0xF4, 0x72, 0xB6),
    C565(0xF4, 0x72, 0xB6)};

static inline int16_t clampS16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}

// 立刻静音：关功放 + 让输出增益快速淡出。只碰 GPIO 和标志位，不调用 audio.*，
// 因此可以在 loop/按键/音频任务任意上下文调用。
void audioMuteOutput() {
  g_gateOpen = false;
  g_clipMuted = false;
  s_validRun = 0;
  s_clipRun = 0;
  if (g_ampOn) {
    digitalWrite(PAY_AUDIO_CTRL, LOW);
    g_ampOn = false;
  }
}

// 库在送 I2S 前逐样本回调（样本已经过库的 Gain() 音量缩放）；必须置 continueI2S=true。
// v13.2：按用户"卡顿无所谓，能听就行，不要不停静音"的要求，这里不再做闸门/削波静音，
// 有样本就原样输出；只记录峰值/帧数/频谱采样供诊断和频谱显示用。
void audio_process_i2s(uint32_t *sample, bool *continueI2S) {
  *continueI2S = true;
  if (!sample) return;
  int16_t l = (int16_t)((*sample >> 16) & 0xFFFF);
  int16_t r = (int16_t)(*sample & 0xFFFF);
  g_sawFrames++;

  int32_t al = l < 0 ? -(int32_t)l : (int32_t)l;
  int32_t ar = r < 0 ? -(int32_t)r : (int32_t)r;
  uint32_t peak = (uint32_t)(al > ar ? al : ar);
  g_peak = peak;
  if (peak > GATE_MIN_LEVEL) lastSoundMs = millis();

  int16_t mono = (int16_t)((l + r) / 2);
  specRing[specW] = mono;
  specW = (specW + 1) % SPEC_N;
}

float goertzelMag(const int16_t *x, float freq, float fs, float gain) {
  float coeff = 2.0f * cosf(2.0f * 3.14159265f * freq / fs);
  float s0, s1 = 0, s2 = 0;
  for (int i = 0; i < SPEC_N; i++) {
    s0 = (float)x[i] * gain + coeff * s1 - s2;
    s2 = s1;
    s1 = s0;
  }
  return sqrtf(s1 * s1 + s2 * s2 - coeff * s1 * s2);
}

void computeSpectrum() {
  int16_t snap[SPEC_N];
  uint16_t start = specW;
  float pk = 0;
  for (int i = 0; i < SPEC_N; i++) {
    snap[i] = specRing[(start + i) % SPEC_N];
    float a = snap[i] < 0 ? -(float)snap[i] : (float)snap[i];
    if (a > pk) pk = a;
  }
  // AGC：把当前帧峰值归一到满幅的 ~43%（14000）。库的音量缩放发生在回调之前，
  // 默认 10% 音量时样本幅度只有满幅的 ~1%，不归一化频谱几乎不动；归一化后
  // 无论音量调 10% 还是 100%、无论哪个台，频谱动态幅度都一致。攻击快、释放慢。
  static float agc = 1000.0f;
  if (pk < 200.0f) pk = 200.0f;
  if (pk > agc)
    agc = agc * 0.4f + pk * 0.6f;
  else
    agc = agc * 0.97f + pk * 0.03f;
  if (agc < 60.0f) agc = 60.0f;
  float gain = 14000.0f / agc;
  if (gain > 200.0f) gain = 200.0f;
  uint32_t sr = audio.getSampleRate();
  if (sr < 8000 || sr > 96000) sr = 44100;
  // 出声时刻由 audio_process_i2s() 直接刷新，这里只负责频谱能量
  for (int b = 0; b < SPEC_BARS; b++) {
    // Goertzel 对 A·sin 的输出 ≈ A·N/2；AGC 把峰值归一到 14000，再算"相对幅度"。
    float mag = goertzelMag(snap, specFreq[b], (float)sr, gain);
    float rel = mag * 2.0f / (float)SPEC_N / 14000.0f;
    // 转 dB 再映射到 0..1：0dB→1，-46dB→0。改线性映射时弱频段全贴底、强频段全顶格，
    // 看起来就是"没动态"；dB 映射让强弱频段都有清楚的高低变化。
    float db = 20.0f * log10f(rel + 1e-5f);
    float v = (db + 46.0f) / 46.0f;
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    if (v > specEnv[b])
      specEnv[b] = v;  // 立刻起
    else
      specEnv[b] = specEnv[b] * 0.86f + v * 0.14f;  // 平滑下落（每 100ms 一步）
    if (specEnv[b] > specPeak[b])
      specPeak[b] = specEnv[b];
    else
      specPeak[b] *= 0.94f;
  }
}

// ====== 电源指示灯（红 4 / 绿 33 / 蓝 13，PWM 共阴）======
// 通道分配（Arduino core 2.0.17 的旧 LEDC API，timer=(ch/2)%4）：
//   屏幕背光由 LovyanGFX 固定占用通道 1 / timer0（lgfx.h 里 cfg.pwm_channel=1）。
//   电源 RGB 必须避开 0~3 通道：第二版曾把红灯挂通道 1，payLEDShow() 的
//   ledcWrite(1,251) 会同时改写背光占空比，而背光为低有效，结果 RGB 电源灯亮、
//   屏幕背光被拉到近乎全灭（现象就是"刷完只有电源灯亮、屏幕黑屏像没开机"）。
//   这里改用通道 4/5/6（timer2/timer3），与背光彻底隔离。
#define LED_CH_R 4
#define LED_CH_G 5
#define LED_CH_B 6
#define LED_PWM_FREQ 20000
void payLEDShow(uint32_t color) {
  ledcWrite(LED_CH_R, (color & 0xff0000) >> 16);
  ledcWrite(LED_CH_G, (color & 0x00ff00) >> 8);
  ledcWrite(LED_CH_B, (color & 0x0000ff));
}

inline void payLEDInit() {
  ledcSetup(LED_CH_R, LED_PWM_FREQ, 8);
  ledcSetup(LED_CH_G, LED_PWM_FREQ, 8);
  ledcSetup(LED_CH_B, LED_PWM_FREQ, 8);
  ledcAttachPin(PAY_LED_RED, LED_CH_R);
  ledcAttachPin(PAY_LED_GREEN, LED_CH_G);
  ledcAttachPin(PAY_LED_BLUE, LED_CH_B);
}

// ====== 台单（v13.10）======
/* 2026-12-26 实测定论（PC + 实机双端验证）：
 *   蜻蜓(qtfm) 全系不可用：PC 3~10KB/s、设备端约 1KB/s，切过去就无声/不停缓冲——弃用。
 *   国内省市台（含江苏交通广播）公开源基本是 HLS(m3u8)：
 *     - 喜马拉雅 CDN live.xmcdn.com：.aac 分段，实测 65kbps / 下载 1.3~4.3MB/s（>30KB/s 硬门槛）；
 *     - 江苏广电 lzlive.vojs.cn：MPEG-TS 分段 —— 库无法直放 TS 封装，v13.11 已下架（7 台）。
 *   v13.11：库的 HLS(m3u8) 通道在无 PSRAM 实机上"解码器初始化成功但收不到数据"，已彻底弃用；
 *     改由固件自己拉 m3u8、把每个 .aac 分段当普通网络文件交给库逐段播放。
 *   v13.12：逐段重连导致每 ~7 秒顿一下（用户反馈"卡顿非常严重"）；改为固件 HLS 合流：
 *     独立任务连续拉分段写 16KB 环形缓冲，库通过 feeder 接口当一条连续 AAC 流解码。
 * 上架硬性门槛（用户要求）：每台实测码率必须 >30kbps 且 PC 端实测吞吐 >30KB/s。
 *   逐台审计后，AsiaFM 的 热歌台(27KB/s)/经典台(19KB/s)/粤语台(15KB/s) 不达标，已剔除；
 *   其余 55 台全部通过（最慢 天空台 avg 55KB/s；HLS 台最低 1.1MB/s）。
 * v13.10 导入 E:\豆包工作\电台 的列表审计结论：
 *   - 江苏 83 条 + 全国 899 条 = 982 条全部是 qtfm 源（lhttp-hw/lhttp.qtfm.cn，且 817 条为 https）。
 *     PC 抽测 8 条：0 条达 30KB/s（6~13KB/s 或超时/报错），与"蜻蜓不可用"结论一致 —— 不上架。
 *   - 国际 30 条非 qtfm：PC 实测 13 条 >30KB/s（https 占 7 条，设备 TLS 内存不够暂不上架；
 *     1 条 A1 中文电台返回 HTML 垃圾已排除），最终 5 条 http 直连上架（见台单末尾"国际·"）。
 * 台序：① 默认台 AsiaFM 天空台（开机必有声）；② 江苏交通广播 FM101.1 + 江苏系列台；
 *       ③ 各地交通台；④ 其余 AsiaFM；⑤ 国际中文台。 */
#ifdef ALT_MP3_SOURCES
std::vector<RadioItem> radios = {
    // v13.24 MP3 版：豆包提供的江苏电台纯直连 MP3 源（江苏电台_纯直连.m3u），https 改 http 避开 TLS 限制
    // 已剔除实测 404 的邳州人民广播电台；江苏交通广播排第 1 位便于默认验证
    {0, "江苏交通广播", "http://lhttp.qtfm.cn/live/4054/64k.mp3"},
    {0, "886武进之声", "http://lhttp-hw.qtfm.cn/live/20150/64k.mp3"},
    {0, "979丹阳之声", "http://lhttp-hw.qtfm.cn/live/20207749/64k.mp3"},
    {0, "997金陵之声", "http://lhttp-hw.qtfm.cn/live/5056/64k.mp3"},
    {0, "AM1161无锡新闻综合广播", "http://lhttp.qtfm.cn/live/2776/64k.mp3"},
    {0, "FM104镇江综合广播", "http://lhttp-hw.qtfm.cn/live/3984/64k.mp3"},
    {0, "FM88.8镇江交通广播", "http://lhttp-hw.qtfm.cn/live/3985/64k.mp3"},
    {0, "FM89.1吴江综合广播", "http://lhttp-hw.qtfm.cn/live/5022050/64k.mp3"},
    {0, "FM93.7无锡新闻综合广播", "http://lhttp-hw.qtfm.cn/live/2777/64k.mp3"},
    {0, "FM96.3镇江文艺广播", "http://lhttp-hw.qtfm.cn/live/4605/64k.mp3"},
    {0, "FM96.7", "http://lhttp-hw.qtfm.cn/live/20211632/64k.mp3"},
    {0, "FM98.8 盐城综合广播", "http://lhttp-hw.qtfm.cn/live/20330/64k.mp3"},
    {0, "宝应人民广播电台", "http://lhttp-hw.qtfm.cn/live/5022457/64k.mp3"},
    {0, "滨海1029", "http://lhttp-hw.qtfm.cn/live/20207779/64k.mp3"},
    {0, "常熟广播声动1008", "http://lhttp.qtfm.cn/live/2791/64k.mp3"},
    {0, "常熟新闻广播", "http://lhttp.qtfm.cn/live/2792/64k.mp3"},
    {0, "常州交通广播", "http://lhttp-hw.qtfm.cn/live/2796/64k.mp3"},
    {0, "常州经济广播", "http://lhttp-hw.qtfm.cn/live/2794/64k.mp3"},
    {0, "常州新闻广播", "http://lhttp-hw.qtfm.cn/live/2798/64k.mp3"},
    {0, "常州音乐广播", "http://lhttp.qtfm.cn/live/2799/64k.mp3"},
    {0, "大丰FM95.1", "http://lhttp.qtfm.cn/live/20211708/64k.mp3"},
    {0, "东海994", "http://lhttp.qtfm.cn/live/20500220/64k.mp3"},
    {0, "阜宁人民广播", "http://lhttp-hw.qtfm.cn/live/20207753/64k.mp3"},
    {0, "赣榆区融媒体中心综合广播", "http://lhttp-hw.qtfm.cn/live/20500216/64k.mp3"},
    {0, "海门人民广播电台", "http://lhttp.qtfm.cn/live/5022640/64k.mp3"},
    {0, "淮安FM104.2", "http://lhttp-hw.qtfm.cn/live/4588/64k.mp3"},
    {0, "淮安车生活广播", "http://lhttp-hw.qtfm.cn/live/5021970/64k.mp3"},
    {0, "淮安交通文艺", "http://lhttp-hw.qtfm.cn/live/4586/64k.mp3"},
    {0, "淮安经典992", "http://lhttp-hw.qtfm.cn/live/15318398/64k.mp3"},
    {0, "淮安经济生活", "http://lhttp-hw.qtfm.cn/live/4587/64k.mp3"},
    {0, "淮安新闻综合", "http://lhttp-hw.qtfm.cn/live/4589/64k.mp3"},
    {0, "江苏财经广播", "http://lhttp-hw.qtfm.cn/live/20015/64k.mp3"},
    {0, "江苏故事广播", "http://lhttp.qtfm.cn/live/20012/64k.mp3"},
    {0, "江苏健康广播", "http://lhttp-hw.qtfm.cn/live/20014/64k.mp3"},
    {0, "江苏经典流行音乐", "http://lhttp-hw.qtfm.cn/live/4938/64k.mp3"},
    {0, "江苏文艺广播", "http://lhttp-hw.qtfm.cn/live/20013/64k.mp3"},
    {0, "江苏新闻广播", "http://lhttp.qtfm.cn/live/4944/64k.mp3"},
    {0, "江苏新闻综合广播", "http://lhttp-hw.qtfm.cn/live/5055/64k.mp3"},
    {0, "江苏音乐广播PlayFM897", "http://lhttp-hw.qtfm.cn/live/4936/64k.mp3"},
    {0, "金湖人民广播电台", "http://lhttp-hw.qtfm.cn/live/15318464/64k.mp3"},
    {0, "靖江交通音乐广播", "http://lhttp.qtfm.cn/live/15318120/64k.mp3"},
    {0, "昆山人民广播电台", "http://lhttp-hw.qtfm.cn/live/20500128/64k.mp3"},
    {0, "连云港交通广播", "http://lhttp-hw.qtfm.cn/live/2775/64k.mp3"},
    {0, "南京音乐广播", "http://lhttp-hw.qtfm.cn/live/4963/64k.mp3"},
    {0, "南通私家车广播", "http://lhttp-hw.qtfm.cn/live/21327/64k.mp3"},
    {0, "南通新闻广播", "http://lhttp-hw.qtfm.cn/live/21277/64k.mp3"},
    {0, "宁听FM885", "http://lhttp.qtfm.cn/live/20500075/64k.mp3"},
    {0, "澎湃907", "http://lhttp-hw.qtfm.cn/live/2789/64k.mp3"},
    {0, "如东新闻综合广播", "http://lhttp-hw.qtfm.cn/live/20579/64k.mp3"},
    {0, "如皋汽车广播", "http://lhttp-hw.qtfm.cn/live/20207734/64k.mp3"},
    {0, "苏州儿童广播", "http://lhttp-hw.qtfm.cn/live/2807/64k.mp3"},
    {0, "苏州交通广播", "http://lhttp-hw.qtfm.cn/live/2806/64k.mp3"},
    {0, "苏州生活广播", "http://lhttp-hw.qtfm.cn/live/2801/64k.mp3"},
    {0, "苏州戏曲广播", "http://lhttp-hw.qtfm.cn/live/20211622/64k.mp3"},
    {0, "苏州新闻广播", "http://lhttp-hw.qtfm.cn/live/2808/64k.mp3"},
    {0, "苏州音乐广播", "http://lhttp-hw.qtfm.cn/live/2803/64k.mp3"},
    {0, "宿迁交通广播", "http://lhttp-hw.qtfm.cn/live/5004/64k.mp3"},
    {0, "宿迁汽车音乐台", "http://lhttp-hw.qtfm.cn/live/21265/64k.mp3"},
    {0, "宿豫人民广播电台", "http://lhttp.qtfm.cn/live/5005/64k.mp3"},
    {0, "睢宁县融媒体中心综合广播 FM93.1", "http://lhttp-hw.qtfm.cn/live/20500191/64k.mp3"},
    {0, "太仓人民广播电台", "http://lhttp-hw.qtfm.cn/live/20207759/64k.mp3"},
    {0, "通州人民广播电台", "http://lhttp-hw.qtfm.cn/live/20211586/64k.mp3"},
    {0, "无锡交通广播", "http://lhttp.qtfm.cn/live/2780/64k.mp3"},
    {0, "无锡经济广播", "http://lhttp-hw.qtfm.cn/live/2778/64k.mp3"},
    {0, "无锡梁溪之声", "http://lhttp-hw.qtfm.cn/live/2782/64k.mp3"},
    {0, "无锡音乐广播", "http://lhttp.qtfm.cn/live/2779/64k.mp3"},
    {0, "盱眙县融媒体中心综合广播", "http://lhttp-hw.qtfm.cn/live/20500051/64k.mp3"},
    {0, "徐州广播FM105", "http://lhttp-hw.qtfm.cn/live/20211623/64k.mp3"},
    {0, "徐州交通广播", "http://lhttp-hw.qtfm.cn/live/4924/64k.mp3"},
    {0, "徐州经典音乐FM942", "http://lhttp-hw.qtfm.cn/live/15318160/64k.mp3"},
    {0, "徐州新闻综合广播", "http://lhttp.qtfm.cn/live/4922/64k.mp3"},
    {0, "徐州音乐广播FM91.9", "http://lhttp-hw.qtfm.cn/live/4923/64k.mp3"},
    {0, "盐城广播FM88.2", "http://lhttp.qtfm.cn/live/20332/64k.mp3"},
    {0, "盐城交通广播", "http://lhttp-hw.qtfm.cn/live/20326/64k.mp3"},
    {0, "盐城音乐广播", "http://lhttp.qtfm.cn/live/5022380/64k.mp3"},
    {0, "扬州YESFM949", "http://lhttp-hw.qtfm.cn/live/2805/64k.mp3"},
    {0, "扬州电台江都广播", "http://lhttp.qtfm.cn/live/5022636/64k.mp3"},
    {0, "扬州交通广播", "http://lhttp.qtfm.cn/live/2804/64k.mp3"},
    {0, "扬州新闻广播", "http://lhttp-hw.qtfm.cn/live/5000/64k.mp3"},
    {0, "仪征人民广播电台 FM94.3", "http://lhttp-hw.qtfm.cn/live/15318182/64k.mp3"},
    {0, "宜兴交通台", "http://lhttp.qtfm.cn/live/3982/64k.mp3"},
    {0, "张家港市融媒体中心综合广播", "http://lhttp-hw.qtfm.cn/live/5021877/64k.mp3"},
};
#else
std::vector<RadioItem> radios = {
    {0, "AsiaFM 亚洲天空台", "http://funradio.cn:8000/funradio"},                 // 直连 192k AAC+
    {0, "江苏交通广播 FM101.1", "http://live.xmcdn.com/live/536/64.m3u8"},         // HLS-AAC 喜马
    {0, "江苏新闻广播 FM93.7", "http://live.xmcdn.com/live/534/64.m3u8"},
    {0, "江苏新闻综合广播 AM702", "http://live.xmcdn.com/live/533/64.m3u8"},
    // v13.11：江苏广电 vojs 的 HLS-TS 分段库无法直接放（TS 封装），已下架；
    // 剩下的 m3u8 全部是喜马拉雅 .aac 分段，由固件侧 HLS 驱动逐段直连播放。
    {0, "苏州交通广播 FM104.8", "http://live.xmcdn.com/live/64/64.m3u8"},
    {0, "苏州新闻广播 FM91.1", "http://live.xmcdn.com/live/63/64.m3u8"},
    {0, "苏州音乐广播 FM94.8", "http://live.xmcdn.com/live/65/64.m3u8"},
    {0, "苏州生活广播 FM96.5", "http://live.xmcdn.com/live/573/64.m3u8"},
    {0, "苏州汽车广播 FM102.8", "http://live.xmcdn.com/live/66/64.m3u8"},
    {0, "苏州戏曲广播 AM846", "http://live.xmcdn.com/live/576/64.m3u8"},
    {0, "南通交通广播 FM92.9", "http://live.xmcdn.com/live/741/64.m3u8"},
    {0, "南通新闻广播 FM97.0", "http://live.xmcdn.com/live/739/64.m3u8"},
    {0, "南通音乐广播 FM91.8", "http://live.xmcdn.com/live/742/64.m3u8"},
    {0, "灌南人民广播电台", "http://live.xmcdn.com/live/2722/64.m3u8"},
    {0, "北京交通广播 FM103.9", "http://live.xmcdn.com/live/93/64.m3u8"},
    {0, "上海交通台 FM105.7", "http://live.xmcdn.com/live/59/64.m3u8"},
    {0, "广东羊城交通广播 FM105.2", "http://live.xmcdn.com/live/248/64.m3u8"},
    {0, "浙江交通之声 FM93", "http://live.xmcdn.com/live/634/64.m3u8"},
    {0, "杭州交通广播 FM91.8", "http://live.xmcdn.com/live/632/64.m3u8"},
    {0, "福建交通广播 FM100.7", "http://live.xmcdn.com/live/790/64.m3u8"},
    {0, "广西交通台 FM100.3", "http://live.xmcdn.com/live/304/64.m3u8"},
    {0, "贵州交通广播 FM95.2", "http://live.xmcdn.com/live/362/64.m3u8"},
    {0, "西安交通广播 FM104.3", "http://live.xmcdn.com/live/1371/64.m3u8"},
    // v13.12：新增西安/陕西本地台（喜马拉雅 xmcdn，实测每段 ~57KB/7s，下载 ~300KB/s）
    {0, "西安音乐广播 FM93.1", "http://live.xmcdn.com/live/1442/64.m3u8"},
    {0, "陕西交通广播 FM91.6", "http://live.xmcdn.com/live/869/64.m3u8"},
    {0, "陕西音乐广播 FM98.8", "http://live.xmcdn.com/live/867/64.m3u8"},
    {0, "MY FM 西安 FM105.5", "http://live.xmcdn.com/live/870/64.m3u8"},
    {0, "新疆交通广播 FM94.9", "http://live.xmcdn.com/live/987/64.m3u8"},
    {0, "温州交通广播 FM103.9", "http://live.xmcdn.com/live/641/64.m3u8"},
    {0, "太原交通广播 FM107", "http://live.xmcdn.com/live/883/64.m3u8"},
    {0, "石家庄交通广播 FM94.6", "http://live.xmcdn.com/live/505/64.m3u8"},
    {0, "秦皇岛交通广播 FM100.4", "http://live.xmcdn.com/live/523/64.m3u8"},
    {0, "保定交通广播 FM104.8", "http://live.xmcdn.com/live/517/64.m3u8"},
    {0, "商丘交通广播", "http://live.xmcdn.com/live/1261/64.m3u8"},
    {0, "衡阳交通广播 FM101.8", "http://live.xmcdn.com/live/1181/64.m3u8"},
    {0, "湖州交通文艺广播 FM103.5", "http://live.xmcdn.com/live/656/64.m3u8"},
    {0, "烟台交通广播", "http://live.xmcdn.com/live/2715/64.m3u8"},
    {0, "乐山音乐交通广播", "http://live.xmcdn.com/live/2703/64.m3u8"},
    {0, "眉山交通音乐广播", "http://live.xmcdn.com/live/2358/64.m3u8"},
    {0, "盘锦交通文艺广播", "http://live.xmcdn.com/live/350/64.m3u8"},
    {0, "牡丹江交通广播", "http://live.xmcdn.com/live/1559/64.m3u8"},
    {0, "辽阳交通文艺广播 FM107.8", "http://live.xmcdn.com/live/2060/64.m3u8"},
    {0, "临汾交通文艺广播", "http://live.xmcdn.com/live/2515/64.m3u8"},
    {0, "运城交通文艺广播 FM101.9", "http://live.xmcdn.com/live/1251/64.m3u8"},
    {0, "恩施交通音乐广播", "http://live.xmcdn.com/live/1434/64.m3u8"},
    {0, "洛阳交通广播", "http://live.xmcdn.com/live/492/64.m3u8"},
    {0, "延安交通音乐广播", "http://live.xmcdn.com/live/2698/64.m3u8"},
    {0, "朝阳交通娱乐广播 AM648", "http://live.xmcdn.com/live/354/64.m3u8"},
    {0, "AsiaFM 亚洲音乐台", "http://asiafm.hk:8000/asiafm"},
    {0, "AsiaFM HD音乐台", "http://asiafm.hk:8000/asiafmhd"},
    {0, "AsiaFM HD音乐台(备播96k)", "http://asiafm.hk:8000/asiahd"},     // 实测 65KB/s
    {0, "AsiaFM HD音乐台(myradio)", "http://asiafm.hk:8000/myradio"},    // 实测 51KB/s
    {0, "AsiaFM 成都965", "http://asiafm.vip:8000/fm965"},
    {0, "AsiaFM 成都965备播", "http://asiafm.vip:8000/live965"},
    // v13.12：国际中文台 5 条在实机网络下基本连不上/长期无声，已全部下架（用户实测不可用）
};
#endif

int marqueeX = 0;
bool marqueeOn = false;
int marqueeMax = 0;
bool airOn = true;

void showStationName() {
  nameSp.clear();
  nameSp.setTextColor(C_NAME, C_CARD);
  String label = radios[curIndex].name;
  int w = nameSp.textWidth(label);
  if (w > 222) {
    marqueeOn = true;
    marqueeMax = w - 222 + 24;
    nameSp.drawString(label, 8 - marqueeX, 2, FONT24B);
  } else {
    marqueeOn = false;
    nameSp.drawString(label, 8, 2, FONT24B);
  }
  nameSp.pushSprite(72, 22);
}

void drawBadge() {
  tft.fillRoundRect(14, 14, 46, 46, 7, C_BADGE);
  char s[8];
  snprintf(s, sizeof(s), "%02d", curIndex + 1);
  tft.setTextDatum(middle_center);
  tft.setTextColor(C_NAME, C_BADGE);
  tft.drawString(s, 37, 38, &fonts::Font4);
  tft.setTextDatum(top_left);
}

void showOnAir() {
  if (airOn) {
    tft.fillCircle(302, 20, 5, C_DOT);
  } else {
    tft.fillCircle(302, 20, 3, C_MUTED);
  }
}

void showSpectrum() {
  // v13.2：按柱增量重画——只清/画高度有变化的柱子，不再每帧整块清屏重画（之前整块闪）。
  static int s_lastH[SPEC_BARS] = {0};
  static int s_lastP[SPEC_BARS] = {-1};
  for (int b = 0; b < SPEC_BARS; b++) {
    int h = (int)(specEnv[b] * 41.0f + 3.5f);
    if (h > 44) h = 44;
    int ph = (int)(specPeak[b] * 41.0f + 3.5f);
    if (ph > 41) ph = 41;  // 峰值小横条画在柱顶上方 3px，41 时正好不越出频谱区
    // 峰值线允许高于当前柱顶（峰值保持后再回落），这样能看到"冲上去再掉下来"的动态
    if (h == s_lastH[b] && ph == s_lastP[b]) continue;
    int x = 18 + b * 18;
    tft.fillRect(x, 168, 14, 44, C_BG);  // 只清这一柱的竖向条带
    if (h > 0) tft.fillRect(x, 168 + 44 - h, 14, h, SPEC_COLORS[b]);
    if (ph > 0) tft.fillRect(x, 168 + 44 - ph - 3, 14, 3, C_DOT);
    s_lastH[b] = h;
    s_lastP[b] = ph;
  }
}

void showVolumeBar() {
  int lit = curVolume * 5 / 21;
  for (int i = 0; i < 5; i++) {
    tft.fillRoundRect(14 + i * 14, 222, 10, 10, 2, i < lit ? C_VOL : C_VOLBG);
  }
}

void showVolumeHint() {
  volSp.clear();
  sprintf(buf, "音量: %d", curVolume);
  volSp.setTextColor(C_DOT, C_BG);
  volSp.drawCentreString(buf, 80, 0);
  volSp.pushSprite(80, 220);
  volHintMs = millis();
}

inline void showClientIP() {
  sprintf(buf, "IP: %s", WiFi.localIP().toString().c_str());
  tft.fillRect(180, 218, 136, 18, C_BG);
  tft.setTextDatum(top_right);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString(buf, 316, 220, FONT16);
  tft.setTextDatum(top_left);
}

// 顶部卡片与日期之间的一行中文诊断（v11 起改成 16px 中文大字，原来 8px 的英文小字
// 在 320×240 屏上根本看不清）。无串口时也能判断卡在哪一环：
// 连接中/播放中/连接失败/待机；缓冲=输入缓冲 KB；等出声=距上次出声秒数；信号=RSSI。
void showDiagLine() {
  char d[64];
  uint32_t now = millis();
  uint32_t base = lastSoundMs ? lastSoundMs : lastSwitchMs;
  uint32_t silent = base ? (now - base) / 1000 : 0;
  const char *ph = g_audioPhase == AP_CONNECTING ? "连接中"
                 : g_audioPhase == AP_RUNNING    ? "播放中"
                 : g_audioPhase == AP_FAILED     ? "连接失败" : "待机";
  uint16_t color = C_NAME;
  if (g_diagEvent[0] && now - g_diagEventMs < 4000) {
    snprintf(d, sizeof(d), "%s", g_diagEvent);
    color = C_DOT;
  } else if (g_audioPhase == AP_RUNNING && lastSoundMs && now - lastSoundMs < 3000) {
    snprintf(d, sizeof(d), "%s 缓冲%uK 有声", ph, (unsigned)(g_bufFilled / 1024));
    color = C_DOT;
  } else if (g_audioPhase == AP_RUNNING) {
    snprintf(d, sizeof(d), "%s 缓冲%uK 等信号", ph, (unsigned)(g_bufFilled / 1024));
  } else {
    snprintf(d, sizeof(d), "%s 缓冲%uK 无声%us 信号%d", ph, (unsigned)(g_bufFilled / 1024),
             (unsigned)silent, (int)WiFi.RSSI());
  }
  tft.fillRect(8, 68, 304, 20, C_BG);
  tft.setTextDatum(top_left);
  tft.setFont(FONT16);
  tft.setTextColor(color, C_BG);
  tft.drawString(d, 10, 70);
}

inline void showCurrentTime() {
  if (time(nullptr) <= 8 * 3600 * 2) {  // 尚未对时：不等待，先显示占位
    dateSp.clear();
    dateSp.pushSprite(0, 90);
    timeSp.clear();
    timeSp.setTextColor(C_TIME, C_BG);
    timeSp.drawCentreString("--:--:--", 160, 0, &fonts::FreeSans24pt7b);
    timeSp.pushSprite(0, 120);
    return;
  }
  time_t now = time(nullptr);
  struct tm info;
  localtime_r(&now, &info);  // 不用 getLocalTime()：未对时时它会阻塞 5 秒
  sprintf(buf, "%d年%d月%d日 星期%s", 1900 + info.tm_year, info.tm_mon + 1,
          info.tm_mday, WEEK_DAYS[info.tm_wday]);
  dateSp.clear();
  dateSp.setTextColor(C_DATE, C_BG);
  dateSp.drawCentreString(buf, 160, 0);
  dateSp.pushSprite(0, 90);
  strftime(buf, 36, "%T", &info);
  timeSp.clear();
  timeSp.setTextColor(C_TIME, C_BG);
  timeSp.drawCentreString(buf, 160, 0, &fonts::FreeSans24pt7b);
  timeSp.pushSprite(0, 120);
}

// ===== v13.14 HLS 逐段播放状态（全局放在 webcfg.h include 之前，/diag 要读）=====
// v13.12 的"环形缓冲+独立下载任务+库 feeder 合流"在无 PSRAM 实机上 7 成台卡缓冲，已弃用。
// v13.14 回到 v13.11 已实机验证"每个台都有声"的逐段网络文件播放；关键修复：不再按 6.4s
// 墙上时间硬切（会截断/重复），改为库把整个 .aac 分段自然播完后经 audio_eof_stream 回调
// 置位 g_hlsSegEof，音频任务再顺序切下一段；重拉列表后按"上一段 URL 的下一段"续播，杜绝回播。
static volatile bool g_hlsMode = false;    // 当前台是 m3u8 分段台（逐段回退模式）
static volatile bool g_hlsSegEof = false;  // 库回调：当前分段已自然播完
static volatile uint32_t g_hlsSegs = 0;    // 本次开机/换台后已开始播放的分段数
static volatile uint32_t g_hlsRefetch = 0; // 重拉 m3u8 次数
static volatile uint32_t g_hlsErr = 0;     // 拉列表失败/续播失败次数
static volatile uint32_t g_hlsLastSwitchMs = 0;  // v13.22：最近一次切段耗时（EOF→新段连接完成）
static volatile uint32_t g_hlsMaxSwitchMs = 0;   // v13.22：本次开机/换台后最大切段耗时



// ====== v10 网页配网 / 局域网后台 ======
// 必须放在 tft、颜色宏、音频队列/OTA 标志等全局之后 include（模块会直接引用它们）
void playNext(int offset);  // 后台的 /next 远程换台要用（定义在后面）
#include "webcfg.h"

// WiFi 最先启动，与后面的屏幕/音频初始化并行
void inline startWifi() {
  WiFi.mode(WIFI_MODE_STA);
  WiFi.setSleep(false);          // 关掉 WiFi 省电模式，降低联网往返延迟（连台、对时更快）
  WiFi.setAutoReconnect(true);   // 掉线后由 Arduino 核心自动重连，loop 里还有一轮主动 reconnect 兜底
  WiFi.persistent(true);         // 让 SDK 也记住最后一次凭据，掉电不丢
  wifiLoad();                    // 读 NVS 里保存的多个 WiFi（最新保存的排第 0 位）
  if (g_wifiCount > 0) {
    WiFi.begin(g_wifiSlots[0].ssid, g_wifiSlots[0].pass);  // 异步发起第一个，与屏幕初始化并行
  } else {
    WiFi.begin();  // 本地无记录：沿用 SDK NVS 里上次成功的凭据（v9 及更早刷机留下的）
  }
}

// 依次尝试已保存的 WiFi；全部失败则开 AP 配网门户并返回 false（setup 走门户分支）。
// v10 起不再用 ESPTouch 智配死等：手机连设备热点、网页选网输密即可。
bool inline autoConfigWifi() {
  tft.setTextColor(C_NAME, C_BG);
  tft.println("Start WiFi Connect!");
  for (int i = 0; i < g_wifiCount; i++) {
    if (i > 0) WiFi.begin(g_wifiSlots[i].ssid, g_wifiSlots[i].pass);  // 第 0 个已在 startWifi() 发起
    Serial.printf("[WIFI] try #%d '%s'\n", i + 1, g_wifiSlots[i].ssid.c_str());
    for (int t = 0; WiFi.status() != WL_CONNECTED && t < WIFI_TRY_MS / 10; t++) delay(10);
    if (WiFi.status() == WL_CONNECTED) break;
    Serial.printf("[WIFI] '%s' failed\n", g_wifiSlots[i].ssid.c_str());
  }
  if (g_wifiCount == 0) {  // 无本地记录：给 SDK 凭据同样的等待窗口
    for (int t = 0; WiFi.status() != WL_CONNECTED && t < WIFI_TRY_MS / 10; t++) delay(10);
  }
  if (WiFi.status() == WL_CONNECTED) {
    tft.println("WiFi Connected, Please Wait...");
    Serial.printf("[WIFI] connected ssid=%s ip=%s rssi=%d\n", WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    return true;
  }
  tft.println("WiFi failed -> config portal");
  portalStart(false);
  return false;
}

// 只发起对时，不等待结果；对时完成后界面自动从占位切换到真实时间。
// 原先在这里死等对时成功，对时服务器不通时会一直卡在开机画面。
void inline startConfigTime() {
  const int timeZone = 8 * 3600;
  configTime(timeZone, 0, "ntp6.aliyun.com", "cn.ntp.org.cn", "ntp.ntsc.ac.cn");
}

void inline setupOTAConfig() {
  ArduinoOTA.onStart([] {
    // 音频只允许音频任务自己停：发 STOP 并等它确认，避免 OTA 写 flash 时音频任务还在跑
    g_otaActive = true;
    AudioCmd stopCmd{AC_STOP, 0};
    if (g_audioQueue) xQueueSend(g_audioQueue, &stopCmd, 0);
    uint32_t t0 = millis();
    while (g_audioPhase != AP_IDLE && millis() - t0 < 1000) delay(10);
    digitalWrite(PAY_AUDIO_CTRL, LOW);
    tft.fillScreen(C_BG);
    tft.setTextColor(C_NAME, C_BG);
    tft.drawCentreString("OTA Update", 160, 60, &fonts::Font4);
    tft.drawRoundRect(58, 158, 204, 20, 4, C_DOT);
  });
  ArduinoOTA.onProgress([](u32_t pro, u32_t total) {
    tft.setTextColor(C_DOT, C_BG);
    sprintf(buf, "%d / %d", pro, total);
    tft.drawCentreString(buf, 160, 120, FONT16);
    int pros = pro * 200 / total;
    tft.fillRoundRect(60, 160, pros, 16, 4, C_BADGE);
  });
  ArduinoOTA.onEnd([] {
    tft.fillScreen(C_BG);
    tft.setTextColor(C_NAME, C_BG);
    tft.drawCentreString("Update Succeed!!", 160, 60, &fonts::Font4);
    tft.setTextColor(C_DOT, C_BG);
    tft.drawCentreString("Restarting...", 160, 140, FONT16);
  });
  ArduinoOTA.begin();
}

// commit=false：长按过程中的屏幕预览，只改数值/界面不发给音频任务；
// commit=true：真正生效（松手提交，或将来其它入口直接调用）。
void nextVolume(int offset, bool commit = true) {
  int vol = curVolume + offset;
  if (vol >= 0 && vol <= VOLUME_MAX_STEP) {
    curVolume = vol;
    if (commit) {
      // 用户手动调音量：目标值立即更新，音频任务收到命令后会终止淡入并直接生效
      g_fadeTarget = (uint8_t)curVolume;
      // audio.* 只允许音频任务调用，这里发命令
      AudioCmd cmd{AC_VOLUME, curVolume};
      if (g_audioQueue) xQueueSend(g_audioQueue, &cmd, 0);
    }
    showVolumeBar();
    showVolumeHint();
  }
}

// ===== v13.12 断电记忆：上次电台 + 音量存 NVS（命名空间 radio）=====
// 开机恢复到上次收听的台（不算换台、不响提示音）；整片擦除刷机会清 NVS，回到默认第 1 台/10% 音量。
static Preferences g_radioPrefs;
static void saveRadioState() {
  g_radioPrefs.begin("radio", false);
  g_radioPrefs.putInt("idx", curIndex);
  g_radioPrefs.putInt("vol", curVolume);
  g_radioPrefs.end();
}
static void loadRadioState() {
  g_radioPrefs.begin("radio", true);
  int idx = g_radioPrefs.getInt("idx", 0);
  int vol = g_radioPrefs.getInt("vol", DEFAULT_VOLUME_STEP);
  g_radioPrefs.end();
  if (idx >= 0 && idx < (int)radios.size()) curIndex = idx;
  if (vol >= 0 && vol <= VOLUME_MAX_STEP) curVolume = vol;
  Serial.printf("[NVS] restore station #%d vol=%d\n", curIndex + 1, curVolume);
}

// v11.3 自检：connecttohost 失败时用裸 WiFiClient 复测，结果写进 g_diagConn
// （后台 /status 的 diag 字段可见），不用串口也能知道卡在哪一环。
// v11.4：加上网关/DNS 和"外网对照"探测——区分"整个外网出不去"还是"只有这个 CDN IP 不通"。
static String tcpProbe(IPAddress ip, uint16_t port, int32_t tmo) {
  WiFiClient c;
  uint32_t t0 = millis();
  bool ok = (c.connect(ip, port, tmo) == 1);
  uint32_t dt = millis() - t0;
  if (ok) c.stop();
  String s = ok ? "ok" : "FAIL";
  s += String((unsigned long)dt);
  s += "ms";
  return s;
}

static void diagnoseConn(const char *host, uint16_t port, const char *path) {
  String msg = "gw=";
  msg += WiFi.gatewayIP().toString();
  msg += " dns=";
  msg += WiFi.dnsIP().toString();
  IPAddress ip;
  if (!WiFi.hostByName(host, ip)) {
    msg += " target=DNSFAIL";
  } else {
    msg += " target=";
    msg += ip.toString();
    msg += " ";
    WiFiClient c;
    uint32_t t0 = millis();
    bool ok = (c.connect(ip, port, 4000) == 1);
    msg += ok ? "ok" : "FAIL";
    msg += String((unsigned long)(millis() - t0));
    msg += "ms";
    if (ok) {
      c.print(String("GET ") + path + " HTTP/1.1\r\nHost: " + host +
              "\r\nIcy-MetaData:2\r\nConnection: close\r\n\r\n");
      uint32_t t1 = millis();
      while (!c.available() && millis() - t1 < 4000) delay(10);
      String line = c.readStringUntil('\n');
      line.trim();
      msg += " HTTP[";
      msg += line;
      msg += "]";
      c.stop();
    }
  }
  // 外网对照：能连百度 80 说明出网正常，问题就只在目标 CDN
  IPAddress bip;
  if (WiFi.hostByName("www.baidu.com", bip)) {
    msg += " baidu=";
    msg += tcpProbe(bip, 80, 2000);
  } else {
    msg += " baidu=DNSFAIL";
  }
  strncpy(g_diagConn, msg.c_str(), sizeof(g_diagConn) - 1);
  g_diagConn[sizeof(g_diagConn) - 1] = 0;
  Serial.printf("[DIAG] %s\n", g_diagConn);
}

// 组装直播流 URL：v13.6 起台单全是 AsiaFM 快源，台项自带完整 URL，直接取用。
static void buildStreamUrl(int idx, char *url, size_t n) {
  snprintf(url, n, "%s", radios[idx].url ? radios[idx].url : "");
}

// ===== v13.14 固件侧 HLS-AAC 逐段驱动（沿用 v13.11 已验证通路 + EOF 顺序续播）=====
// 喜马拉雅 m3u8 是 ~7 秒一个 .aac 分段（ADTS，带 Content-Length），直接交给库当普通
// 网络文件(ST_WEBFILE)播。v13.14 与 v13.11 的区别：不按墙上时间 6.4s 硬切，而是等库把
// 整个分段自然播完（audio_eof_stream 回调），再严格按列表顺序切下一段。
#define HLS_MAX_SEG 8
static char g_hlsUrl[HLS_MAX_SEG][192];
static uint8_t g_hlsUrlCount = 0;  // 只在音频任务里读写
static int g_hlsPos = -1;
static char g_hlsLastUrl[192] = {0};  // 上一段实际开始播放的 URL（重拉列表后定位续播）
// v13.24：段播放期间提前解析好的下一段 URL（EOF 时直接取用，零网络等待）
static char g_hlsPendingUrl[192] = {0};
static bool g_hlsPendingValid = false;
static uint32_t g_hlsSegStartMs = 0;  // 当前分段连接成功的时刻

// v13.21：后台预取 m3u8 列表（只存最多 8 条分段 URL，约 1.5KB，不缓存在线音频本体）。
// 段尾 hlsNextUrl 需要新列表时直接取预取结果，省掉 0.1~0.2 秒的 HTTP 往返。
static char g_pfUrl[HLS_MAX_SEG][192];
static volatile int g_pfCount = 0;
static volatile bool g_pfReady = false;
static char g_pfM3u8[176] = {0};
static portMUX_TYPE g_pfMux = portMUX_INITIALIZER_UNLOCKED;

static void hlsPrefetchSetSrc(const char *src) {
  portENTER_CRITICAL(&g_pfMux);
  if (src) {
    strncpy(g_pfM3u8, src, sizeof(g_pfM3u8) - 1);
    g_pfM3u8[sizeof(g_pfM3u8) - 1] = 0;
  } else {
    g_pfM3u8[0] = 0;
  }
  g_pfReady = false;
  g_pfCount = 0;
  portEXIT_CRITICAL(&g_pfMux);
}

// 拉取并解析 m3u8 到指定数组（阻塞最多 ~2.5 秒；buf 由调用方提供，避免多任务共用静态缓冲）
static bool hlsFetchPlaylistInto(const char *m3u8Url, char (*dst)[192], int maxSegs, int *cntOut,
                                 char *buf, size_t bufSz) {
  *cntOut = 0;
  const char *p = strstr(m3u8Url, "://");
  if (!p) return false;
  p += 3;
  char host[64];
  int hl = 0;
  while (p[hl] && p[hl] != ':' && p[hl] != '/' && hl < 63) { host[hl] = p[hl]; hl++; }
  host[hl] = 0;
  int port = 80;
  const char *q = p + hl;
  if (*q == ':') {
    port = atoi(q + 1);
    q = strchr(q, '/');
    if (!q) q = "/";
  }
  const char *path = (*q == '/') ? q : "/";
  char dir[64];
  strncpy(dir, path, sizeof(dir) - 1);
  dir[sizeof(dir) - 1] = 0;
  char *slash = strrchr(dir, '/');
  if (slash) slash[1] = 0; else strcpy(dir, "/");

  WiFiClient c;
  // v13.24：m3u8 只有几百字节，超时收紧（connect 0.8s / 读取 1.2s），失败快速重试，
  // 避免一次慢请求把段尾切换拖成 2~3 秒（实测曾出现 swmax=2998ms）。
  c.setTimeout(900);
  if (!c.connect(host, (uint16_t)port, 800)) return false;
  c.printf("GET %s HTTP/1.0\r\nHost: %s\r\nAccept: */*\r\nConnection: close\r\n\r\n", path, host);
  size_t n = 0;
  uint32_t t0 = millis();
  while (n < bufSz - 1 && millis() - t0 < 1200) {
    int av = c.available();
    if (av > 0) {
      int want = (int)(bufSz - 1 - n);
      if (av > want) av = want;
      int rd = c.read((uint8_t *)buf + n, av);
      if (rd > 0) { n += rd; t0 = millis(); continue; }
    }
    if (!c.connected()) break;
    delay(2);
  }
  c.stop();
  buf[n] = 0;
  char *body = strstr(buf, "\r\n\r\n");
  if (!body) return false;
  body += 4;
  char *line = body;
  int cnt = 0;
  while (line && *line && cnt < maxSegs) {
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    size_t ll = strlen(line);
    while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' ')) line[--ll] = 0;
    if (line[0] && line[0] != '#') {
      char full[192];
      if (strncmp(line, "http", 4) == 0) snprintf(full, sizeof(full), "%s", line);
      else snprintf(full, sizeof(full), "http://%s%s%s", host, dir, line);
      if (strlen(full) < sizeof(dst[0])) {
        strcpy(dst[cnt], full);
        cnt++;
      }
    }
    line = nl ? nl + 1 : nullptr;
  }
  *cntOut = cnt;
  return cnt > 0;
}

// 音频任务里同步拉取（阻塞最多 ~2.5 秒）
static bool hlsFetchPlaylist(const char *m3u8Url) {
  static char buf[2048];
  int cnt = 0;
  bool ok = hlsFetchPlaylistInto(m3u8Url, g_hlsUrl, HLS_MAX_SEG, &cnt, buf, sizeof(buf));
  g_hlsUrlCount = (uint8_t)cnt;
  return ok;
}

// 后台预取任务：每 ~1.5 秒拉一次当前 HLS 台的 m3u8（v13.24 由 2.4s 加密），
// 最新列表放进 g_pfUrl 供段播放期间提前解析下一段、段尾零等待取用。
// 放 core0 最低优先级（1 < 音频任务 5），网络阻塞时靠 delay/yield 让出 CPU，不影响播放/网页。
static void hlsPrefetchTask(void *param) {
  (void)param;
  static char buf[2048];
  static char tmp[HLS_MAX_SEG][192];
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    if (!g_hlsMode || g_audioPhase != AP_RUNNING || paused) continue;
    char src[176];
    portENTER_CRITICAL(&g_pfMux);
    strncpy(src, g_pfM3u8, sizeof(src) - 1);
    src[sizeof(src) - 1] = 0;
    portEXIT_CRITICAL(&g_pfMux);
    if (!src[0]) continue;
    int cnt = 0;
    if (hlsFetchPlaylistInto(src, tmp, HLS_MAX_SEG, &cnt, buf, sizeof(buf)) && cnt > 0) {
      int copy = cnt > HLS_MAX_SEG ? HLS_MAX_SEG : cnt;
      portENTER_CRITICAL(&g_pfMux);
      // 期间若已换台（src 变了）则丢弃这份旧台列表
      if (strcmp(g_pfM3u8, src) == 0) {
        memcpy(g_pfUrl, tmp, (size_t)copy * sizeof(g_pfUrl[0]));
        g_pfCount = copy;
        g_pfReady = true;
      }
      portEXIT_CRITICAL(&g_pfMux);
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// 首播准备：拉 m3u8 并选起始分段（倒数第二段，接近直播且留一段余量）。
// 返回起始分段 URL；列表拉取失败返回 nullptr（调用方按连台失败处理，3s 后同台重试）。
static const char *hlsBegin(int idx) {
  g_hlsPos = -1;
  g_hlsLastUrl[0] = 0;
  g_hlsSegEof = false;
  g_hlsSegs = 0;
  g_hlsRefetch = 0;
  g_hlsErr = 0;
  g_hlsLastSwitchMs = 0;
  g_hlsMaxSwitchMs = 0;
  g_hlsPendingValid = false;
  g_hlsPendingUrl[0] = 0;
  g_hlsSegStartMs = millis();
  hlsPrefetchSetSrc(radios[idx].url);  // v13.21：通知后台预取任务开始刷这个台的列表
  if (!hlsFetchPlaylist(radios[idx].url)) {
    g_hlsErr++;
    return nullptr;
  }
  g_hlsPos = (g_hlsUrlCount >= 3) ? (int)g_hlsUrlCount - 2 : 0;
  if (g_hlsPos >= (int)g_hlsUrlCount) g_hlsPos = 0;
  strncpy(g_hlsLastUrl, g_hlsUrl[g_hlsPos], sizeof(g_hlsLastUrl) - 1);
  g_hlsLastUrl[sizeof(g_hlsLastUrl) - 1] = 0;
  Serial.printf("[HLS] begin playlist %u segs, start idx %d\n", (unsigned)g_hlsUrlCount, g_hlsPos);
  return g_hlsUrl[g_hlsPos];
}

// 一段自然播完后取下一段 URL：本地队列顺序前进；队列用完则重拉 m3u8，并按"上一段 URL"
// 在新列表中精确定位，只播它后面的新段，绝不回播旧段（修 v13.11 的 6 秒重复）。
// 最多尝试 6 轮，仍取不到返回 nullptr，交由同台重试兜底。
// v13.22：优先用后台预取列表（零等待）；若列表里当前段已是最新段（预取列表可能已过时），
// 立刻同步重拉一次 m3u8（约 20~30ms）再定位，不再 delay(400)×6 空等（最坏 2.4s）。
// v13.24：非阻塞地提前解析下一段 URL（本地队列有就直接取；预取列表已就绪就用它定位）。
// 只做内存操作不发网络请求；列表未就绪或停在最新段则返回 false，等后台预取刷新后音频任务再试。
static bool hlsResolveNextAvailable() {
  if (g_hlsPendingValid) return true;
  int next = g_hlsPos + 1;
  if (next < (int)g_hlsUrlCount) {
    g_hlsPos = next;
    strncpy(g_hlsPendingUrl, g_hlsUrl[g_hlsPos], sizeof(g_hlsPendingUrl) - 1);
    g_hlsPendingUrl[sizeof(g_hlsPendingUrl) - 1] = 0;
    g_hlsPendingValid = true;
    return true;
  }
  bool haveList = false;
  portENTER_CRITICAL(&g_pfMux);
  if (g_pfReady && g_pfCount > 0) {
    int c = g_pfCount;
    if (c > HLS_MAX_SEG) c = HLS_MAX_SEG;
    for (int i = 0; i < c; i++) {
      strncpy(g_hlsUrl[i], g_pfUrl[i], sizeof(g_hlsUrl[0]) - 1);
      g_hlsUrl[i][sizeof(g_hlsUrl[0]) - 1] = 0;
    }
    g_hlsUrlCount = (uint8_t)c;
    g_pfReady = false;
    haveList = true;
  }
  portEXIT_CRITICAL(&g_pfMux);
  if (!haveList) return false;
  g_hlsRefetch++;
  int found = -1;
  for (int i = 0; i < (int)g_hlsUrlCount; i++) {
    if (strcmp(g_hlsUrl[i], g_hlsLastUrl) == 0) { found = i; break; }
  }
  if (found >= 0 && found + 1 < (int)g_hlsUrlCount) {
    g_hlsPos = found + 1;
  } else if (found < 0) {
    g_hlsPos = (g_hlsUrlCount >= 3) ? (int)g_hlsUrlCount - 2 : 0;
    if (g_hlsPos >= (int)g_hlsUrlCount) return false;
  } else {
    // 预取列表停在当前段，尚未滚动出新段：保留列表等下次预取
    g_hlsPos = found;
    return false;
  }
  strncpy(g_hlsPendingUrl, g_hlsUrl[g_hlsPos], sizeof(g_hlsPendingUrl) - 1);
  g_hlsPendingUrl[sizeof(g_hlsPendingUrl) - 1] = 0;
  g_hlsPendingValid = true;
  return true;
}

static const char *hlsNextUrl() {
  int next = g_hlsPos + 1;
  if (next < (int)g_hlsUrlCount) {
    g_hlsPos = next;
    return g_hlsUrl[g_hlsPos];
  }
  char m3u[176];
  snprintf(m3u, sizeof(m3u), "%s", radios[curIndex].url);
  bool forceSync = false;  // 置位后本轮跳过预取，强制同步拉列表
  for (int tries = 0; tries < 6; tries++) {
    g_lastTaskMs = millis();  // 列表请求可能阻塞数秒，喂狗避免误判音频任务卡死而重启
    bool haveList = false;
    if (!forceSync) {
      portENTER_CRITICAL(&g_pfMux);
      if (g_pfReady && g_pfCount > 0) {
        int c = g_pfCount;
        if (c > HLS_MAX_SEG) c = HLS_MAX_SEG;
        for (int i = 0; i < c; i++) {
          strncpy(g_hlsUrl[i], g_pfUrl[i], sizeof(g_hlsUrl[0]) - 1);
          g_hlsUrl[i][sizeof(g_hlsUrl[0]) - 1] = 0;
        }
        g_hlsUrlCount = (uint8_t)c;
        g_pfReady = false;
        haveList = true;
      }
      portEXIT_CRITICAL(&g_pfMux);
    }
    bool okList = haveList;
    if (haveList) {
      g_hlsRefetch++;
    } else if (hlsFetchPlaylist(m3u)) {
      g_hlsRefetch++;
      okList = true;
      forceSync = true;
    } else {
      g_hlsErr++;
      delay(150);
      forceSync = true;
      continue;
    }
    if (okList) {
      int found = -1;
      for (int i = 0; i < (int)g_hlsUrlCount; i++) {
        if (strcmp(g_hlsUrl[i], g_hlsLastUrl) == 0) { found = i; break; }
      }
      if (found >= 0 && found + 1 < (int)g_hlsUrlCount) {
        g_hlsPos = found + 1;
        return g_hlsUrl[g_hlsPos];
      }
      if (found < 0) {
        // 上一段已滑出直播窗口：从倒数第二段继续（新直播边缘，不会重复刚播的内容）
        g_hlsPos = (g_hlsUrlCount >= 3) ? (int)g_hlsUrlCount - 2 : 0;
        if (g_hlsPos < (int)g_hlsUrlCount) return g_hlsUrl[g_hlsPos];
      }
      // found 恰为列表最新段：先同步重拉一次；只有同步列表仍无新段才短等再试
      if (!forceSync) {
        forceSync = true;
        continue;
      }
      delay(150);
    }
  }
  return nullptr;
}

// 分段自然播完后的切段播放（只在音频任务上下文调用，所有 audio.* 仍归该任务独占）
static void hlsAdvance() {
  // v13.22：切段不再做"音量归零 + 等样本 + 15ms 淡入"。DMA 尾部约 370ms，足够盖住新段
  // 握手（实测 20~30ms）；人为的 0→目标 淡入会在每段交界制造一次音量塌陷/顿挫。
  // 切段爆音根因（同采样率重复重配 I2S）已在 v13.20 库补丁消除，这里保持当前音量直接续播。
  uint32_t tSwitch = millis();
  char nextUrl[192];
  const char *u;
  if (g_hlsPendingValid) {
    // v13.24：用播放期间提前解析好的下一段（正常路径零网络等待）
    strncpy(nextUrl, g_hlsPendingUrl, sizeof(nextUrl) - 1);
    nextUrl[sizeof(nextUrl) - 1] = 0;
    g_hlsPendingValid = false;
    u = nextUrl;
  } else {
    u = hlsNextUrl();
  }
  if (!u) {
    g_audioPhase = AP_FAILED;
    g_failGen = g_activeGen;
    g_failAtMs = millis();
    Serial.println("[HLS] next segment unavailable -> same-station retry");
    return;
  }
  strncpy(g_hlsLastUrl, u, sizeof(g_hlsLastUrl) - 1);
  g_hlsLastUrl[sizeof(g_hlsLastUrl) - 1] = 0;
  g_lastTaskMs = millis();
  uint32_t t0 = millis();
  bool ok = audio.connecttohost(u);
  g_lastTaskMs = millis();
  if (ok) {
    g_hlsSegs++;
    g_audioPhase = AP_RUNNING;
    lastAttemptMs = millis();
    // 功放保持开着（本来就没关）；音量直接保持当前档位，不淡入
    digitalWrite(PAY_AUDIO_CTRL, HIGH);
    g_ampOn = true;
    g_gateOpen = true;
    g_fadeActive = false;
    audio.setVolume((uint8_t)curVolume);
    g_hlsSegStartMs = millis();
    uint32_t sw = millis() - tSwitch;
    g_hlsLastSwitchMs = sw;
    if (sw > g_hlsMaxSwitchMs) g_hlsMaxSwitchMs = sw;
    Serial.printf("[HLS] seg %u connected (%ums), switch %ums\n",
                  (unsigned)g_hlsSegs, (unsigned)(millis() - t0), (unsigned)sw);
  } else {
    g_audioPhase = AP_FAILED;
    g_failGen = g_activeGen;
    g_failAtMs = millis();
    Serial.println("[HLS] segment connect failed -> same-station retry");
  }
}

// 音频库弱回调的强定义：网络文件（HLS 每个 .aac 分段）自然播完时在音频任务上下文执行。
// 这里只置标志，真正的换段在 audioTask 主循环里做（避免在库回调深处重入 audio）。
void audio_eof_stream(const char *info) {
  (void)info;
  if (g_hlsMode) g_hlsSegEof = true;
}

// ====== 音频独占任务：所有 audio.* 调用都在这里 ======
// 队列里可积压多条命令；排空时若连续多条 AC_PLAY，只执行最后一条（连按切台不排队）。
// 播放态用 0 超时轮询，尽量高频 audio.loop() 喂解码；空闲态等 20ms 省 CPU。
void connectStation(int idx) {
  if (g_otaActive) return;
  // v11：先静音再换台。库音量先归零，让正在播的最后一小段变安静，再关功放并显式停流，
  // 否则 stopSong 之后 I2S 的 DMA 会把最后一段缓冲反复送出，功放放大成"呲啦"巨响。
  audio.setVolume(0);
  delay(30);
  audioMuteOutput();
  audio.stopSong();
  // v13.4：提示音已改由按键松手时独立任务立刻播放，这里只负责静默连台（不再响）。
  char url[160];
  buildStreamUrl(idx, url, sizeof(url));
  // v13.16：m3u8 台走"逐段网络文件 + 自然播完顺序续播"（v13.11 已验证每台有声的通路）
  bool isHls = (strstr(url, ".m3u8") != nullptr);
  const char *playUrl = url;
  if (isHls) {
    g_hlsMode = true;
    playUrl = hlsBegin(idx);
    if (!playUrl) {
      g_audioPhase = AP_FAILED;
      g_failGen = g_activeGen;
      g_failAtMs = millis();
      Serial.printf("[CONN] HLS playlist fail #%d\n", idx + 1);
      return;
    }
  } else {
    g_hlsMode = false;
    g_hlsSegEof = false;
    hlsPrefetchSetSrc(nullptr);  // 非 HLS 台：停掉后台预取
  }
  g_audioPhase = AP_CONNECTING;
  g_activeGen = g_reqGen;
  lastAttemptMs = millis();
  Serial.printf("[CONN] #%d id=%u %s%s\n", idx + 1, (unsigned)radios[idx].id, playUrl,
                isHls ? " [hls-seg]" : "");
  uint32_t t0 = millis();
  bool ok = audio.connecttohost(playUrl);  // 最多阻塞 setConnectionTimeout 的秒数
  uint32_t cost = millis() - t0;
  g_lastTaskMs = millis();
  if (g_otaActive) {
    audio.stopSong();
    g_audioPhase = AP_IDLE;
    return;
  }
  if (ok) {
    g_fatalGen = 0;  // 连接成功清掉旧致命标记，避免误判重连
    g_audioPhase = AP_RUNNING;
    lastAttemptMs = millis();
    g_connOk++;
    // v13.2：连上就开功放、常开输出（不再靠"闸门"等样本；卡顿无所谓，能听就行）
    digitalWrite(PAY_AUDIO_CTRL, HIGH);
    g_ampOn = true;
    g_gateOpen = true;
    // 电台音量淡入（不淡出）：先静音，再由音频任务在 FADEIN_MS 内升到目标音量
    g_fadeTarget = (uint8_t)curVolume;
    g_fadeStartMs = millis();
    g_fadeActive = true;
    audio.setVolume(0);
    if (isHls) {
      g_hlsPendingValid = false;
      g_hlsSegStartMs = millis();
    }
    Serial.printf("[CONN] OK #%d in %lums, fade-in to %u\n",
                  idx + 1, (unsigned long)cost, (unsigned)curVolume);
  } else {
    g_audioPhase = AP_FAILED;
    g_connFail++;
    // 首次失败 + 之后每 20 次做一次裸 socket 自检（结果进 /status 的 diag 字段）
    if (g_connFail == 1 || g_connFail % 20 == 0) {
      const char *u = radios[idx].url;
      const char *h = strstr(u, "://");
      h = h ? h + 3 : u;
      int hl = 0;
      while (h[hl] && h[hl] != ':' && h[hl] != '/') hl++;
      char host[48];
      if (hl > 47) hl = 47;
      memcpy(host, h, hl);
      host[hl] = 0;
      const char *pth = strchr(h, '/');
      diagnoseConn(host, 80, pth ? pth : "/");
    }
    g_failGen = g_activeGen;  // 主循环用代号比对，过期台的失败不会误触发重试
    g_failAtMs = millis();
    Serial.printf("[CONN] FAIL #%d in %lums (will keep retrying same station)\n",
                  idx + 1, (unsigned long)cost);
  }
}

void handleAudioCmd(const AudioCmd &cmd) {
  switch (cmd.type) {
  case AC_PLAY:
  case AC_PLAY_SILENT:
    connectStation(cmd.value);
    break;
  case AC_PAUSE_TOGGLE:
    audio.pauseResume();  // 连接阻塞期间按的暂停会在连接返回后排空到这里补执行
    // 暂停后库不再写 I2S → 必须静音；恢复后由音频任务重新打开功放
    if (paused) audioMuteOutput();
    break;
  case AC_VOLUME:
    // 用户手动音量优先：立即结束淡入，直接落到指定音量
    g_fadeActive = false;
    audio.setVolume((uint8_t)cmd.value);
    break;
  case AC_STOP:
    audio.setVolume(0);
    audioMuteOutput();
    audio.stopSong();
    g_hlsMode = false;
    g_hlsSegEof = false;
    hlsPrefetchSetSrc(nullptr);
    g_audioPhase = AP_IDLE;
    break;
  default:
    break;
  }
}

void audioTask(void *param) {
  AudioCmd cmd;
  for (;;) {
    g_lastTaskMs = millis();
    TickType_t wait = (g_audioPhase == AP_RUNNING) ? 0 : pdMS_TO_TICKS(20);
    if (xQueueReceive(g_audioQueue, &cmd, wait) == pdTRUE) {
      do {
        // 后面还排着换台命令：当前这条是连按中的旧台，直接丢弃，只连最后一个
        if (isPlayCmd(cmd.type)) {
          AudioCmd next;
          if (xQueuePeek(g_audioQueue, &next, 0) == pdTRUE && isPlayCmd(next.type)) {
            continue;
          }
        }
        handleAudioCmd(cmd);
      } while (xQueueReceive(g_audioQueue, &cmd, 0) == pdTRUE);
    }
    if (g_audioPhase == AP_RUNNING && !g_otaActive) {
      // 音量淡入推进：每轮按已进行时间重算线性电平（0..目标刻度）
      if (g_fadeActive) {
        uint32_t el = millis() - g_fadeStartMs;
        uint32_t dur = FADEIN_MS;
        if (el >= dur) {
          audio.setVolume(g_fadeTarget);
          g_fadeActive = false;
        } else {
          uint8_t v = (uint8_t)((uint32_t)g_fadeTarget * el / dur);
          audio.setVolume(v);
        }
      }
      // 保证功放在播：暂停恢复、提示音结束（会关功放）后都需要重新打开
      if (!paused && !g_ampOn) {
        digitalWrite(PAY_AUDIO_CTRL, HIGH);
        g_ampOn = true;
        g_gateOpen = true;
      }
      audio.loop();
      g_bufFilled = audio.inBufferFilled();
      // v13.24：分段开始 0.6s 后提前解析下一段 URL（仅内存操作不发网），避免 EOF 才现拉 m3u8
      if (g_hlsMode && !g_hlsPendingValid && (uint32_t)(millis() - g_hlsSegStartMs) >= 600) {
        hlsResolveNextAvailable();
      }
      // v13.14：HLS 分段自然播完（库回调置位）→ 在音频任务里顺序切下一段
      if (g_hlsMode && g_hlsSegEof && !paused) {
        g_hlsSegEof = false;
        hlsAdvance();
      }
      // 让出一个 tick：网络断流时上面的 loop() 可能不阻塞，避免饿死 IDLE 触发看门狗
      vTaskDelay(1);
    }
  }
}

void requestStation(int idx) {
  g_reqGen++;
  AudioCmd cmd{AC_PLAY_SILENT, idx};
  // 队列满只可能发生在连接长时间阻塞 + 狂按的极端情况：清空旧命令保留最新台
  if (xQueueSend(g_audioQueue, &cmd, 0) != pdTRUE) {
    xQueueReset(g_audioQueue);
    xQueueSend(g_audioQueue, &cmd, 0);
  }
}

void playNext(int offset) {
  int total = radios.size();
  curIndex += offset;
  if (curIndex >= total) {
    curIndex %= total;
  } else if (curIndex < 0) {
    curIndex += total;
  }
  paused = false;
  saveRadioState();  // 断电记忆：记住当前台（音量变化在松手提交时另存）
  uint32_t now = millis();
  lastSwitchMs = now;
  lastSoundMs = 0;
  g_sameAttempts = 0;
  g_fatalGen = 0;
  audioMuteOutput();       // 按下换台键的瞬间就静音，不等音频任务排到命令
  // 先刷界面给即时反馈，连台交给后台任务，按键处理立即返回
  marqueeX = 0;
  drawBadge();
  showStationName();
  requestStation(curIndex);
}

// 音频库的事件回调（运行在音频任务上下文）：连接失败/格式不支持时记录当前请求代号，
// 由 loop 统一跳台。代号比对保证"已被新按键取代的旧连接"的失败不会误跳当前台。
void audio_info(const char *info) {
  if (!info) return;
  // 库的连接/HTTP/解码事件原文全部上串口：黑屏无声时这是最关键的证据
  Serial.printf("[A] %s\n", info);
  strncpy(g_lastInfo, info, sizeof(g_lastInfo) - 1);  // 同时留一份给后台 /status 远程查看
  g_lastInfo[sizeof(g_lastInfo) - 1] = 0;
  if (strstr(info, "failed!") || strstr(info, "not supported") ||
      strstr(info, "Connection failed")) {
    g_fatalGen = g_activeGen;
    g_failAtMs = millis();  // 从报错时刻起做 3s 退避，再同台重试
  }
}

void togglePause() {
  paused = !paused;
  // 无论是否正在连接都只入队：连接期间按下的暂停会在连接返回后由音频任务补执行
  AudioCmd cmd{AC_PAUSE_TOGGLE, 0};
  if (g_audioQueue) xQueueSend(g_audioQueue, &cmd, 0);
  if (!paused) lastSoundMs = millis();  // 恢复播放后重新给断流计时
}

// 短按：松手即触发（OneButton 未注册双击时单击立即判定）
void onButtonClick(void *p) {
  u32_t pin = (u32_t)p;
  switch (pin) {
  case PAY_KEY_ON:
    playNext(5);
    break;
  case PAY_KEY_REFRESH:
    togglePause();
    break;
  case PAY_KEY_ADD:
    playNext(1);
    break;
  case PAY_KEY_MINUS:
    playNext(-1);
    break;
  default:
    break;
  }
}

// 长按期间每 300ms 连发一次：只做音量预览（屏幕数值变，声音暂不变）
void onButtonDuringLongPress(void *p) {
  u32_t pin = (u32_t)p;
  if (pin == PAY_KEY_ADD) nextVolume(1, false);
  if (pin == PAY_KEY_MINUS) nextVolume(-1, false);
}

// 松手（抬起即发生）：提交预览的音量；ON 长按=跳 10 台也在松手时执行
void onButtonLongPressStop(void *p) {
  u32_t pin = (u32_t)p;
  if (pin == PAY_KEY_ON) {
    playNext(10);
    return;
  }
  if (pin == PAY_KEY_ADD || pin == PAY_KEY_MINUS) {
    g_fadeTarget = (uint8_t)curVolume;
    AudioCmd cmd{AC_VOLUME, curVolume};
    if (g_audioQueue) xQueueSend(g_audioQueue, &cmd, 0);
    showVolumeHint();
    saveRadioState();  // 断电记忆：松手提交的新音量入库
  }
}

void inline setupButtons() {
  const u32_t btnPins[] = {PAY_KEY_ON, PAY_KEY_ADD, PAY_KEY_MINUS, PAY_KEY_REFRESH};
  // 不注册双击：OneButton 只要注册了双击，单击就得等满 clickMs 才能判定
  // （原先 280ms 的迟滞即由此而来）；次要功能全部改为长按
  for (size_t i = 0; i < sizeof(kButtons) / sizeof(kButtons[0]); i++) {
    OneButton *btn = kButtons[i];
    btn->setup(btnPins[i]);
    btn->setDebounceMs(20);
    btn->setClickMs(0);
    btn->setPressMs(450);
    btn->setLongPressIntervalMs(300);  // 长按连发间隔（音量）
    btn->attachClick(onButtonClick, (void *)btnPins[i]);
    btn->attachDuringLongPress(onButtonDuringLongPress, (void *)btnPins[i]);
    btn->attachLongPressStop(onButtonLongPressStop, (void *)btnPins[i]);
  }
}

void inline setupAudoPlayer() {
  pinMode(PAY_AUDIO_CTRL, OUTPUT);
  // v11：开机不急着开功放（开机瞬间 I2S 还没数据，DMA 送的是未初始化内容），
  // 由输出闸门在确认真实出声后再打开功放。
  digitalWrite(PAY_AUDIO_CTRL, LOW);
  g_ampOn = false;
  // v13.4：输入缓冲从默认 16KB 加到 40KB（约 5 秒 64k 音频）。源站是"攒几秒发一波"的
  // 突发流，缓冲够大才能扛住 3~6 秒的发送空窗，不再一空窗就断音/重连。
  // v13.9：输入缓冲 40KB → 24KB。无 PSRAM 的 ESP32 DRAM 很紧（WiFi+lwIP ~40KB + 本缓冲 +
  // AAC 解码器 20.6KB），40KB 会把堆切成碎片导致换台后 AAC 解码器初始化失败（无信号）。
  // 24KB 仍可容纳 192kbps 流约 1 秒、且保留 10KB 预缓冲门槛。
  // v13.24：24KB→32KB，源站抖动容忍从约 2.8s 提到约 3.8s（heap 剩余约 42KB，需上机看 /status heap）。
  audio.setBufsize(32768, -1);
  audio.setPinout(PAY_AUDIO_SCLK, PAY_AUDIO_LRCK, PAY_AUDIO_SDATA,
                  PAY_AUDIO_CLKIN);
  // TCP 连接 6 秒连不上即放弃（HTTP 80 端口）：蜻蜓慢签的 TCP/响应偶发要 4~12 秒，
  // 4 秒会把一部分其实能响的台误判失败；配合失败补连和 30 秒总窗口一起工作。
  audio.setConnectionTimeout(6000, 6000);
  g_audioQueue = xQueueCreate(12, sizeof(AudioCmd));
  // 音频独占任务放 core0（Arduino loopTask 在 core1）：联网/解码不卡按键和刷屏。
  // 栈 8KB：connecttohost 内有较大的局部数组，4KB 余量不足。
  xTaskCreatePinnedToCore(audioTask, "radioAudio", 6144, nullptr, 5, nullptr, 0);
  // v13.21：m3u8 列表后台预取任务（core0 最低优先级、只下几百字节列表，不抢音频任务）
  xTaskCreatePinnedToCore(hlsPrefetchTask, "hlsPrefetch", 6144, nullptr, 1, nullptr, 0);
  // 初始音量入队，早于 setup() 末尾的 playNext(0)，保证先设音量再连台
  AudioCmd volCmd{AC_VOLUME, curVolume};
  xQueueSend(g_audioQueue, &volCmd, 0);
}

void inline setupUI() {
  for (int b = 0; b < SPEC_BARS; b++) {
    specFreq[b] = 100.0f * powf(80.0f, (float)b / (SPEC_BARS - 1));
  }
  // v12.2：全部精灵改 8 位色深。16 位时这 5 个精灵共占约 79KB RAM，MP3 解码器在连台
  // 那一刻申请连续内存失败（库报 "The MP3Decoder could not be initialized" → 一直无声）。
  // 8 位后约 40KB，省下的 40KB 足够解码器用；颜色是 RGB332，肉眼差别很小。
  nameSp.setColorDepth(8);
  nameSp.createSprite(222, 30);
  dateSp.setColorDepth(8);
  dateSp.createSprite(320, 16);
  timeSp.setColorDepth(8);
  timeSp.createSprite(320, 36);
  volSp.setColorDepth(8);
  volSp.createSprite(160, 16);
  tft.fillScreen(C_BG);
  tft.fillRoundRect(8, 8, 304, 58, 8, C_CARD);
  tft.drawRoundRect(8, 8, 304, 58, 8, C_VOLBG);
  drawBadge();
  showOnAir();
  showVolumeBar();
}

// 启动哨兵：每个关键步骤前后打印，刷机后黑屏时用串口看最后一条 [BOOT] 即知卡在哪
void bootLog(const char *step) {
  Serial.printf("[BOOT] %s\n", step);
  Serial.flush();
}

void setup() {
  Serial.begin(115200);
  delay(100);  // 等 USB-UART 就绪，避免漏掉最前面的日志
  // v11.4：记录这次是怎么启动的（PANIC/WDT/BROWNOUT/SW…），后台 /status 可查
  g_bootCount++;
  g_rtcReason = (int)rtc_get_reset_reason(0);
  strncpy(g_rstReason, resetReasonName(esp_reset_reason()), sizeof(g_rstReason) - 1);
  g_rstReason[sizeof(g_rstReason) - 1] = 0;
  Serial.printf("\n[BOOT] ===== PayBox Radio %s (%s %s) =====\n",
                FW_VERSION, __DATE__, __TIME__);
  bootLog("serial ok");
  startWifi();  // 与下面的屏幕初始化并行，不白等
  bootLog("wifi begin (async)");
  tft.init();
  tft.setFont(FONT16);
  tft.setBrightness(90);  // v11：原 30 偏暗，屏幕上的中文说明/诊断行看不清
  bootLog("tft init + backlight ok");
  payLEDInit();
  payLEDShow(C_LED);
  bootLog("power led ok (LEDC ch4/5/6, backlight stays ch1)");
  loadRadioState();  // v13.12：恢复断电前收听的电台与音量（NVS）
  setupUI();
  bootLog("ui sprites ok");
  setupButtons();
  bootLog("buttons ok");
  setupAudoPlayer();
  bootLog("audio task created");
  if (!autoConfigWifi()) {
    // 门户模式：屏幕已在 portalStart() 里画好；不启动 OTA/NTP/收音机，loop 走门户分支
    bootLog("wifi failed -> AP portal mode (no radio, no OTA)");
    return;
  }
  webStartServer();  // 局域网后台 + mDNS
  bootLog("wifi connected / web backend started");
  setupOTAConfig();
  startConfigTime();
  bootLog("ota + ntp started");
  tft.fillScreen(C_BG);
  tft.fillRoundRect(8, 8, 304, 58, 8, C_CARD);
  tft.drawRoundRect(8, 8, 304, 58, 8, C_VOLBG);
  drawBadge();
  showOnAir();
  showClientIP();
  showVolumeBar();
  showCurrentTime();
  // 开机播放上次记住的台（首次/擦除后为第 1 台）
  playNext(0);
  bootLog("playNext(0) requested (restored station), setup complete");
}

void loop() {
  // v13：网络升级期间只喂 ArduinoOTA，其余（刷屏/频谱/网页/心跳）全部停掉。
  // 之前设备边收包边刷屏，每包 ACK 太慢，espota 的 10 秒 ACK 超时导致反复推送失败。
  if (g_otaActive) {
    ArduinoOTA.handle();
    delay(1);
    return;
  }

  // 按键最先轮询，出手最快
  for (auto *btn : kButtons) {
    btn->tick();
  }
  uint32_t ms = millis();

  // v10：长按 REFRESH 3 秒开/退配网门户；门户模式下只跑 DNS+网页，其余收音机逻辑全部跳过
  webPollRefreshLongPress(ms);
  if (g_portalMode) {
    webPortalLoop(ms);
    return;
  }
  webLoop();  // 局域网后台轮询（一次 handleClient，开销极小）
  ArduinoOTA.handle();  // v11.4：每轮都调（原来 1 秒一次会让网络 OTA 慢到超时）

  // ===== v9 策略：电台不设时间、一直等、绝不自动换台 =====
  // 只有两种失败需要处理，且都只是"间隔 3 秒重新连接当前台"，无限重试：
  //   a) connecttohost 直接返回失败（AP_FAILED + 代号匹配）；
  //   b) 库回调报致命错误（failed!/not supported，代号匹配）。
  // 慢源首帧等几十秒也没关系——没有任何静音/超时跳台逻辑。换台只响应按键。
  if (!paused) {
    bool failedNow = (g_audioPhase == AP_FAILED && g_failGen == g_reqGen) ||
                     (g_fatalGen == g_reqGen && g_audioPhase != AP_CONNECTING);
    if (failedNow && ms - g_failAtMs >= RETRY_SAME_MS) {
      g_sameAttempts++;
      Serial.printf("[WAIT] keep waiting #%d '%s', same-station reconnect attempt %lu\n",
                    curIndex + 1, radios[curIndex].name.c_str(),
                    (unsigned long)g_sameAttempts);
      setDiagEvent("WAIT retry same");
      g_fatalGen = 0;  // 清旧标记；若新连接仍失败，audio_info 会重新置位
      requestStation(curIndex);
    }
  }

  // 音频任务卡死兜底：v12 起只记日志、不重启——之前设备每 10 秒被软件重启一次，
  // 把连台和自检全打断（重启原因实测为 SW，就是我们自己的 ESP.restart()）。
  if (!g_otaActive && g_lastTaskMs && ms - g_lastTaskMs > TASK_WATCHDOG_MS) {
    static uint32_t lastWarnMs = 0;
    if (ms - lastWarnMs > 10000) {
      lastWarnMs = ms;
      Serial.println(F("[keepalive] audio task slow (no restart)"));
    }
  }

  // v13.2：不再因断流自动静音（"卡顿无所谓，能听就行"）。DMA 空了会自动清零，
  // 库恢复写入后声音自然回来。
  // v13.4：源站突发发送、3~6 秒没有新字节很常见，靠 40KB 缓冲扛过去即可；只有
  // "既没有新解码帧、缓冲字节数也完全不变"持续 STALL_RECONNECT_MS(18s) 才同台重连。
  static uint32_t lastFrames = 0;
  static uint32_t lastBufSeen = 0;
  static uint32_t stallStartMs = 0;
  static bool stalling = false;
  static uint32_t lastReconnectMs = 0;
  if (g_audioPhase == AP_RUNNING && !paused && !g_otaActive) {
    if (g_sawFrames != lastFrames || g_bufFilled != lastBufSeen) {
      lastFrames = g_sawFrames;
      lastBufSeen = g_bufFilled;
      stalling = false;
    } else if (!stalling) {
      stalling = true;
      stallStartMs = ms;
    }
    if (stalling && ms - stallStartMs > STALL_RECONNECT_MS &&
        ms - lastReconnectMs > STALL_RECONNECT_MS) {
      lastReconnectMs = ms;
      g_sameAttempts++;
      g_stallReconnects++;
      Serial.printf("[STALL] no frames/no data for %lums, reconnect same station '%s' (stall #%lu)\n",
                    (unsigned long)(ms - stallStartMs), radios[curIndex].name.c_str(),
                    (unsigned long)g_stallReconnects);
      setDiagEvent("源站断流 重连");
      requestStation(curIndex);
    }
  } else {
    stalling = false;
    lastFrames = g_sawFrames;
    lastBufSeen = g_bufFilled;
  }

  // 运行中 WiFi 掉线：除核心的自动重连外，每 5 秒再主动 reconnect 一次兜底
  if (WiFi.status() != WL_CONNECTED && ms - lastWifiTryMs > WIFI_RETRY_MS) {
    lastWifiTryMs = ms;
    Serial.println(F("[keepalive] wifi down, call WiFi.reconnect()"));
    WiFi.reconnect();
  }

  if (ms - (uint32_t)check1s > 1000) {
    check1s = ms;
    // 每 10 秒一行心跳到串口，方便现场判断 phase/缓冲/断流时长/堆/信号
    static uint32_t lastHbMs = 0;
    if (ms - lastHbMs > 10000) {
      lastHbMs = ms;
      Serial.printf("[hb] up=%lus phase=%u idx=%d/%d buf=%u silent=%lums gate=%d amp=%d clip=%u frames=%u peak=%u heap=%u rssi=%d wifi=%d ip=%s\n",
                    (unsigned long)(ms / 1000), (unsigned)g_audioPhase,
                    curIndex + 1, (int)radios.size(), (unsigned)g_bufFilled,
                    lastSoundMs ? (unsigned long)(ms - lastSoundMs) : 0UL,
                    (int)g_gateOpen, (int)g_ampOn, (unsigned)g_clipEvents,
                    (unsigned)g_sawFrames, (unsigned)g_peak,
                    ESP.getFreeHeap(), WiFi.RSSI(), (int)WiFi.status(),
                    WiFi.localIP().toString().c_str());
    }
  }
  if (ms - check1sTime >= 1000) {
    check1sTime = ms;
    showCurrentTime();
  }
  // 诊断行 2Hz 刷新：不依赖串口，屏幕上直接看 phase/缓冲/断流秒数/信号
  static uint32_t checkDiag = 0;
  if (ms - checkDiag >= 500) {
    checkDiag = ms;
    showDiagLine();
  }
  if (ms - check60ms >= 100) {  // v13.2：频谱刷新 100ms + 按柱增量重画，避免整屏闪烁
    check60ms = ms;
    if (!paused) computeSpectrum();
    showSpectrum();
  }
  if (ms - check250ms >= 250) {
    check250ms = ms;
    if (marqueeOn) {
      marqueeX += 8;
      if (marqueeX > marqueeMax) marqueeX = 0;
      showStationName();
    }
  }
  if (ms - check700ms >= 700) {
    check700ms = ms;
    airOn = !airOn;
    showOnAir();
  }
  if (volHintMs && ms - volHintMs > 1500) {
    volHintMs = 0;
    volSp.clear();
    volSp.pushSprite(80, 220);
  }
}
