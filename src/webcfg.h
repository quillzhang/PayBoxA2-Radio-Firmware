#ifndef __WEBCFG_H__
#define __WEBCFG_H__

// ====== v10 网页配网 / 局域网后台 ======
// 目标：换 WiFi 不再刷机。开机连不上已存网络 → 自动开 AP 门户（手机连热点弹窗配网）；
// 正常连网时常驻 80 端口局域网后台（换网/删网/改密/重启/网页上传固件）；
// 长按 REFRESH 键 3 秒可随时手动开/退配网门户。
// 只用 Arduino core 2.0.17 自带库：WiFi / WebServer / DNSServer / Preferences / ESPmDNS / Update，
// 不新增 lib_deps。所有请求都在现有 loop() 里轮询处理，不新建网络任务；
// audio.* 仍然只在 audioTask 里调用（网页升级前只通过队列发 AC_STOP）。
// 本文件由 main.cpp 在音频相关全局变量之后 include，会直接引用 tft / g_audioQueue /
// g_otaActive / AudioCmd / AC_STOP / PAY_KEY_REFRESH / PAY_AUDIO_CTRL / FW_VERSION。

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <Update.h>

// 最多记住 5 个 WiFi；最新保存的排第 0 位，开机优先尝试
#define MAX_WIFI_SLOTS 5
// 开机时每个已存网络的等待上限
#define WIFI_TRY_MS 10000
// 手动进入的配网门户：5 分钟没有任何网页请求就自动退出（重启回到收音机）
#define PORTAL_MANUAL_TIMEOUT_MS 300000UL
#define WEB_DEFAULT_USER "admin"
#define WEB_DEFAULT_PASS "paybox123"
// 配网热点的固定密码：纯数字、无大小写，照屏幕输入即可（WPA2 要求至少 8 位）。
// 若想换成每台设备不同的随机数字码，可改 portalStart() 里的生成逻辑。
#define PORTAL_AP_PASS "12345678"

Preferences g_prefs;
WebServer g_server(80);
DNSServer g_dns;

bool g_portalMode = false;      // 当前处于 AP 配网门户（loop 走门户分支，不碰收音机 UI）
bool g_portalManual = false;    // 门户由按键手动打开（带 5 分钟无操作超时）
bool g_serverStarted = false;
uint32_t g_portalActivityMs = 0;
char g_portalSsid[40] = {0};
char g_portalPass[20] = {0};
char g_portalStatus[80] = {0};
char g_webUser[24] = WEB_DEFAULT_USER;
char g_webPass[32] = WEB_DEFAULT_PASS;

struct WifiSlot {
  String ssid;
  String pass;
};
WifiSlot g_wifiSlots[MAX_WIFI_SLOTS];
int g_wifiCount = 0;

void portalStatus(const char *msg);

// ---------- NVS：多 WiFi 列表 + 后台账号 ----------
static String jsonEscape(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') {
      o += '\\';
      o += c;
    } else if (c >= 32) {
      o += c;
    }
  }
  return o;
}

void wifiLoad() {
  g_wifiCount = 0;
  g_prefs.begin("paybox", true);
  int n = g_prefs.getInt("wn", 0);
  if (n > MAX_WIFI_SLOTS) n = MAX_WIFI_SLOTS;
  for (int i = 0; i < n; i++) {
    char k[8];
    snprintf(k, sizeof(k), "ws%d", i);
    String s = g_prefs.getString(k, "");
    if (s.length() == 0) continue;  // 跳过损坏/空槽位
    snprintf(k, sizeof(k), "wp%d", i);
    g_wifiSlots[g_wifiCount].ssid = s;
    g_wifiSlots[g_wifiCount].pass = g_prefs.getString(k, "");
    g_wifiCount++;
  }
  String u = g_prefs.getString("user", WEB_DEFAULT_USER);
  String p = g_prefs.getString("pass", WEB_DEFAULT_PASS);
  strncpy(g_webUser, u.c_str(), sizeof(g_webUser) - 1);
  g_webUser[sizeof(g_webUser) - 1] = 0;
  strncpy(g_webPass, p.c_str(), sizeof(g_webPass) - 1);
  g_webPass[sizeof(g_webPass) - 1] = 0;
  g_prefs.end();
  Serial.printf("[WEB] loaded %d saved wifi, web user '%s'\n", g_wifiCount, g_webUser);
}

void wifiSave() {
  g_prefs.begin("paybox", false);
  g_prefs.putInt("wn", g_wifiCount);
  for (int i = 0; i < MAX_WIFI_SLOTS; i++) {
    char k[8];
    snprintf(k, sizeof(k), "ws%d", i);
    if (i < g_wifiCount) g_prefs.putString(k, g_wifiSlots[i].ssid);
    else g_prefs.remove(k);
    snprintf(k, sizeof(k), "wp%d", i);
    if (i < g_wifiCount) g_prefs.putString(k, g_wifiSlots[i].pass);
    else g_prefs.remove(k);
  }
  g_prefs.end();
}

void wifiAddOrUpdate(const String &ssid, const String &pass) {
  int idx = -1;
  for (int i = 0; i < g_wifiCount; i++) {
    if (g_wifiSlots[i].ssid == ssid) {
      idx = i;
      break;
    }
  }
  if (idx >= 0) {  // 已存在：先摘掉，再插到第 0 位
    for (int i = idx; i < g_wifiCount - 1; i++) g_wifiSlots[i] = g_wifiSlots[i + 1];
    g_wifiCount--;
  }
  int n = g_wifiCount < MAX_WIFI_SLOTS ? g_wifiCount : MAX_WIFI_SLOTS - 1;
  for (int i = n; i > 0; i--) g_wifiSlots[i] = g_wifiSlots[i - 1];
  g_wifiSlots[0].ssid = ssid;
  g_wifiSlots[0].pass = pass;
  g_wifiCount = n + 1;
  wifiSave();
  Serial.printf("[WEB] saved wifi '%s' (total %d)\n", ssid.c_str(), g_wifiCount);
}

bool wifiForget(const String &ssid) {
  int idx = -1;
  for (int i = 0; i < g_wifiCount; i++) {
    if (g_wifiSlots[i].ssid == ssid) {
      idx = i;
      break;
    }
  }
  if (idx < 0) return false;
  for (int i = idx; i < g_wifiCount - 1; i++) g_wifiSlots[i] = g_wifiSlots[i + 1];
  g_wifiCount--;
  wifiSave();
  Serial.printf("[WEB] forgot wifi '%s' (total %d)\n", ssid.c_str(), g_wifiCount);
  return true;
}

// ---------- 认证 ----------
// 门户模式靠 AP 的 WPA2 密码（显示在设备屏幕上）把关，不再叠加 Basic Auth；
// 局域网后台模式一律要求 Basic Auth。任一请求都会刷新门户的"最后活动"时间。
bool webAuthed() {
  g_portalActivityMs = millis();
  return g_portalMode || g_server.authenticate(g_webUser, g_webPass);
}

bool webAuth() {
  if (webAuthed()) return true;
  g_server.requestAuthentication(BASIC_AUTH, "PayBoxA2", "Login required");
  return false;
}

// ---------- 页面（放 PROGMEM，不占 RAM）----------
static const char WEB_PAGE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PayBox A2 网络后台</title>
<style>
body{font-family:-apple-system,"PingFang SC","Microsoft YaHei",sans-serif;margin:0;padding:16px;background:#2b1633;color:#fff1f2}
h1{font-size:18px;margin:0 0 12px}
.card{background:#4a2048;border-radius:10px;padding:12px;margin-bottom:12px}
label{display:block;font-size:13px;color:#d8a7c8;margin:8px 0 4px}
input,select,button{width:100%;box-sizing:border-box;padding:9px;border-radius:8px;border:1px solid #5e305c;background:#2b1633;color:#fff1f2;font-size:15px}
button{background:#fb7185;color:#2b1633;border:0;font-weight:600;margin-top:10px}
table{width:100%;font-size:14px;border-collapse:collapse}td{padding:4px 0}
.mut{color:#d8a7c8;font-size:12px}
.warn{color:#fde047;font-size:12px}
.row{display:flex;gap:8px;margin-top:6px}
.row span{flex:1;line-height:36px}
.row button{width:76px;margin:0}
</style></head><body>
<h1>PayBox A2 收音机 · 网络后台</h1>
<div class="card"><table id="st"><tr><td class="mut">读取状态中…</td></tr></table></div>
<div class="card"><b>连接 WiFi</b>
<label>附近的网络（先点扫描）</label><select id="sel"></select>
<button type="button" onclick="scan()">扫描附近 WiFi</button>
<form method="POST" action="/wifi">
<label>网络名称 SSID</label><input name="ssid" id="ssid" required>
<label>密码（开放网络留空）</label><input name="pass" type="password" autocomplete="off">
<button type="submit">连接并保存</button></form>
<p class="mut">配网热点下会先实测连接成功才保存；局域网后台下直接保存并重启，若密码错误，重启后设备会自动回到配网热点，按屏幕提示重新配即可。</p></div>
<div class="card"><b>已保存的网络（开机按顺序尝试）</b><div id="saved"></div></div>
<div class="card"><b>后台登录账号</b>
<form method="POST" action="/pass">
<label>用户名</label><input name="user" value="admin">
<label>新密码（至少 4 位）</label><input name="pass" type="password" autocomplete="new-password" required>
<button type="submit">修改</button></form>
<p class="mut">首次默认 admin / paybox123。忘记密码时，长按设备 REFRESH 键 3 秒进配网热点后可在此重设。</p></div>
<div class="card"><b>固件升级</b>
<form method="POST" action="/update" enctype="multipart/form-data">
<input type="file" name="fw" accept=".bin" required>
<button type="submit">上传并升级</button></form>
<p class="warn">请上传 app_firmware.bin（约 2.3MB）。升级期间不要断电，完成后设备自动重启。</p></div>
<div class="card"><form method="POST" action="/reboot"><button type="submit">重启设备</button></form></div>
<script>
function esc(s){return String(s).replace(/[&<>"]/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c];});}
function status(){fetch('/status').then(function(r){return r.json();}).then(function(d){
var h='<tr><td>模式</td><td>'+esc(d.mode)+'</td></tr>'+
'<tr><td>当前网络</td><td>'+esc(d.ssid)+'</td></tr>'+
'<tr><td>IP</td><td>'+esc(d.ip)+'</td></tr>'+
'<tr><td>信号</td><td>'+esc(d.rssi)+' dBm</td></tr>'+
'<tr><td>固件</td><td>'+esc(d.fw)+'</td></tr>'+
'<tr><td>剩余内存</td><td>'+esc(d.heap)+' B</td></tr>';
document.getElementById('st').innerHTML=h;
var s='';for(var i=0;i<d.saved.length;i++){s+='<form class="row" method="POST" action="/forget">'+
'<input type="hidden" name="ssid" value="'+esc(d.saved[i])+'"><span>'+esc(d.saved[i])+'</span>'+
'<button type="submit">删除</button></form>';}
document.getElementById('saved').innerHTML=s||'<p class="mut">暂无</p>';});}
function scan(){document.getElementById('sel').innerHTML='<option>扫描中…</option>';
fetch('/scan').then(function(r){return r.json();}).then(function(list){
var s='';for(var i=0;i<list.length;i++){s+='<option value="'+esc(list[i].ssid)+'">'+esc(list[i].ssid)+'  '+list[i].rssi+'dBm'+(list[i].enc?' 加密':'')+'</option>';}
document.getElementById('sel').innerHTML=s||'<option>没扫到网络</option>';
document.getElementById('sel').onchange=function(){document.getElementById('ssid').value=this.value;};
if(list.length){document.getElementById('ssid').value=list[0].ssid;}});}
status();
</script></body></html>
)HTML";

// ---------- 各个请求的处理 ----------
void webSendMsg(const String &msg, bool ok) {
  String h = F("<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
               "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
               "<title>PayBox A2</title></head><body style=\"background:#2b1633;color:#fff1f2;"
               "font-family:sans-serif;padding:24px\"><h2 style=\"color:");
  h += ok ? "#fde047" : "#fb7185";
  h += "\">";
  h += msg;
  h += F("</h2><p><a style=\"color:#f472b6\" href=\"/\">返回后台</a></p></body></html>");
  g_server.send(200, "text/html; charset=utf-8", h);
}

void webSendStatus() {
  String j = "{";
  j += "\"mode\":\"";
  j += g_portalMode ? "AP 配网热点" : "局域网后台";
  j += "\",\"ssid\":\"";
  j += jsonEscape(WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("-"));
  j += "\",\"ip\":\"";
  if (WiFi.status() == WL_CONNECTED) j += WiFi.localIP().toString();
  else if (g_portalMode) j += WiFi.softAPIP().toString();
  else j += "-";
  j += "\",\"rssi\":";
  j += String(WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0);
  j += ",\"fw\":\"";
  j += FW_VERSION;
  j += "\",\"heap\":";
  j += String(ESP.getFreeHeap());
  j += ",\"heapMax\":";
  j += String(ESP.getMaxAllocHeap());  // 最大连续空闲块：解码器申请内存看的是它
  // v11.2：音频内部状态远程可查（没串口时靠它定位"没滴声/没声音"卡在哪一环）
  j += ",\"up\":";          j += String((unsigned long)(millis() / 1000));
  j += ",\"phase\":";       j += String((unsigned)g_audioPhase);
  j += ",\"idx\":";         j += String(curIndex + 1);
  j += ",\"total\":";       j += String((int)radios.size());
  j += ",\"buf\":";         j += String((unsigned)g_bufFilled);
  j += ",\"gate\":";        j += String((int)g_gateOpen);
  j += ",\"amp\":";         j += String((int)g_ampOn);
  j += ",\"clip\":";        j += String((unsigned)g_clipEvents);
  j += ",\"frames\":";      j += String((unsigned)g_sawFrames);
  j += ",\"peak\":";        j += String((unsigned)g_peak);
  j += ",\"tries\":";       j += String((unsigned long)g_sameAttempts);
  j += ",\"taskAge\":";     j += String(g_lastTaskMs ? (unsigned long)(millis() - g_lastTaskMs) : 0UL);
  j += ",\"connOk\":";      j += String((unsigned)g_connOk);
  j += ",\"connFail\":";    j += String((unsigned)g_connFail);
  j += ",\"stalls\":";      j += String((unsigned)g_stallReconnects);
  j += ",\"info\":\"";
  j += jsonEscape(String(g_lastInfo));
  j += "\",\"diag\":\"";
  j += jsonEscape(String(g_diagConn));
  j += "\",\"rst\":\"";
  j += String(g_rstReason);
  j += "\",\"rtc\":";
  j += String(g_rtcReason);
  j += ",\"boots\":";
  j += String((unsigned long)g_bootCount);
  j += ",\"saved\":[";
  for (int i = 0; i < g_wifiCount; i++) {
    if (i) j += ",";
    j += "\"";
    j += jsonEscape(g_wifiSlots[i].ssid);
    j += "\"";
  }
  j += "]}";
  g_server.send(200, "application/json", j);
}

// 扫描只在用户主动点"扫描"时执行（扫描会让 STA 停顿几秒，听收音机时不自动扫）
void webSendScan() {
  int n = WiFi.scanNetworks();
  String j = "[";
  for (int i = 0; i < n; i++) {
    if (i) j += ",";
    j += "{\"ssid\":\"";
    j += jsonEscape(WiFi.SSID(i));
    j += "\",\"rssi\":";
    j += String((int)WiFi.RSSI(i));
    j += ",\"enc\":";
    j += (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "0" : "1";
    j += "}";
  }
  j += "]";
  WiFi.scanDelete();
  Serial.printf("[WEB] scan -> %d networks\n", n);
  g_server.send(200, "application/json", j);
}

// v13.4 诊断：在 loop 任务里用裸 TCP 下载测设备真实下载速率
// GET /probe?host=xxx&path=/yyy&port=80&secs=8
void webHandleProbe() {
  String host = g_server.arg("host");
  String path = g_server.arg("path");
  int port = g_server.hasArg("port") ? g_server.arg("port").toInt() : 80;
  int secs = g_server.hasArg("secs") ? g_server.arg("secs").toInt() : 8;
  if (secs > 20) secs = 20;
  if (host.length() == 0) host = "mirrors.aliyun.com";
  if (path.length() == 0) path = "/ubuntu/ls-lR.gz";
  WiFiClient c;
  uint32_t t0 = millis();
  bool ok = c.connect(host.c_str(), port, 5000);
  uint32_t connMs = millis() - t0;
  String j = "{";
  j += "\"host\":\"";
  j += jsonEscape(host);
  j += "\",\"ok\":";
  j += ok ? "true" : "false";
  j += ",\"connMs\":";
  j += String(connMs);
  if (ok) {
    c.print(String("GET ") + path + " HTTP/1.1\r\nHost: " + host +
            "\r\nConnection: close\r\n\r\n");
    uint32_t total = 0, t1 = millis(), firstMs = 0, lastMs = millis(), lastTotal = 0;
    String samples = "";
    while (millis() - t1 < (uint32_t)secs * 1000) {
      int av = c.available();
      if (av > 0) {
        uint8_t b[1024];
        int n = c.read(b, av > 1024 ? 1024 : av);
        if (n > 0) {
          if (!firstMs) firstMs = millis() - t1 + 1;
          total += (uint32_t)n;
        }
      } else {
        if (!c.connected()) break;
        delay(1);
      }
      if (millis() - lastMs >= 1000) {
        lastMs = millis();
        if (samples.length()) samples += ",";
        samples += String((unsigned long)(total - lastTotal));
        lastTotal = total;
      }
    }
    j += ",\"firstMs\":";
    j += String(firstMs);
    j += ",\"bytes\":";
    j += String(total);
    j += ",\"perSec\":[";
    j += samples;
    j += "]";
    c.stop();
  }
  j += "}";
  g_server.send(200, "application/json", j);
}

void webHandleWifi() {
  String ssid = g_server.arg("ssid");
  ssid.trim();
  String pass = g_server.arg("pass");
  if (ssid.length() == 0) {
    webSendMsg("网络名称不能为空", false);
    return;
  }
  if (g_portalMode) {
    // 门户模式：客户端连在设备热点上，STA 通道空闲，可以先实测再决定是否保存
    char msg[64];
    snprintf(msg, sizeof(msg), "正在连接 %s", ssid.c_str());
    portalStatus(msg);
    Serial.printf("[WEB] portal: test connect '%s' (pass len %u)\n", ssid.c_str(),
                  (unsigned)pass.length());  // 只记长度，不打印明文密码
    WiFi.persistent(false);  // 实测期间不让 SDK 覆盖已记住的凭据
    WiFi.mode(WIFI_MODE_APSTA);
    WiFi.disconnect(false, false);  // 清掉残留 STA 状态/旧认证，避免干扰本次连接（不影响 AP）
    delay(100);
    WiFi.begin(ssid, pass);
    bool ok = false;
    uint32_t t0 = millis();
    while (millis() - t0 < 25000) {  // 慢路由认证+DHCP 给足 25s
      if (WiFi.status() == WL_CONNECTED) {
        ok = true;
        break;
      }
      delay(200);
    }
    wl_status_t failSt = WiFi.status();
    WiFi.persistent(true);
    if (!ok) {
      WiFi.softAP(g_portalSsid, g_portalPass);  // 失败时确保配网热点仍在
      const char *shortWhy = (failSt == WL_CONNECT_FAILED || failSt == WL_NO_SSID_AVAIL)
                                 ? "认证失败或找不到网络"
                                 : "连接超时/信号弱";
      char smsg[80];
      snprintf(smsg, sizeof(smsg), "%s（状态码%d），请核对后重试", shortWhy, (int)failSt);
      portalStatus(smsg);
      Serial.printf("[WEB] portal: connect failed status=%d passLen=%u\n", (int)failSt,
                    (unsigned)pass.length());
      String tip = (failSt == WL_CONNECT_FAILED)
                       ? "认证失败：请确认 WiFi 密码正确（路由器密码区分大小写，首尾不要带空格）。"
                       : "连接超时或找不到该网络：请确认是 2.4GHz WiFi、信号足够强，可靠近路由器重试。";
      webSendMsg(tip + " 设备仍在配网热点，可返回重试。", false);
      return;
    }
    wifiAddOrUpdate(ssid, pass);
    portalStatus("已连接，正在重启");
    Serial.printf("[WEB] portal: connected '%s' ip=%s, restarting\n", ssid.c_str(),
                  WiFi.localIP().toString().c_str());
    webSendMsg("连接成功：" + ssid + "，设备将重启进入收音机。", true);
    delay(1500);
    ESP.restart();
  }
  // 局域网后台：一旦发起新连接，本机就会离开当前网络，浏览器收不到响应；
  // 因此直接保存并重启，开机按顺序尝试，失败自动回到配网热点。
  wifiAddOrUpdate(ssid, pass);
  Serial.printf("[WEB] lan: saved '%s', restarting\n", ssid.c_str());
  webSendMsg("已保存：" + ssid + "，设备将重启并连接新网络。若密码错误，重启后会自动回到配网热点。", true);
  delay(1200);
  ESP.restart();
}

void webHandleForget() {
  String ssid = g_server.arg("ssid");
  wifiForget(ssid);
  g_server.sendHeader("Location", "/", true);
  g_server.send(302, "text/plain", "");
}

void webHandlePass() {
  String u = g_server.arg("user");
  u.trim();
  String p = g_server.arg("pass");
  if (u.length() == 0 || p.length() < 4) {
    webSendMsg("用户名不能为空，密码至少 4 位", false);
    return;
  }
  strncpy(g_webUser, u.c_str(), sizeof(g_webUser) - 1);
  g_webUser[sizeof(g_webUser) - 1] = 0;
  strncpy(g_webPass, p.c_str(), sizeof(g_webPass) - 1);
  g_webPass[sizeof(g_webPass) - 1] = 0;
  g_prefs.begin("paybox", false);
  g_prefs.putString("user", g_webUser);
  g_prefs.putString("pass", g_webPass);
  g_prefs.end();
  Serial.printf("[WEB] web account updated, user '%s'\n", g_webUser);
  webSendMsg("后台账号已更新，下次登录生效。", true);
}

void webHandleReboot() {
  Serial.println("[WEB] reboot requested");
  webSendMsg("设备正在重启…", true);
  delay(800);
  ESP.restart();
}

// 网页上传固件：multipart 流式写入 Update，不在内存里缓存整包
static bool s_otaAuthed = false;
static bool s_otaBegun = false;
static uint32_t s_otaStartMs = 0;  // 上传开始时刻，用于"卡住不结束"的兜底重启
#define WEB_OTA_STALL_MS 120000UL

void webUpdateUpload() {
  HTTPUpload &up = g_server.upload();
  if (up.status == UPLOAD_FILE_START) {
    s_otaAuthed = webAuthed();
    s_otaBegun = false;
    if (!s_otaAuthed) return;
    Serial.printf("[WEB] firmware upload start: %s (%u bytes)\n", up.filename.c_str(),
                  (unsigned)up.totalSize);
    s_otaStartMs = millis();
    // 与 ArduinoOTA onStart 一致：先让音频任务自己停，再写 flash
    g_otaActive = true;
    AudioCmd stopCmd{AC_STOP, 0};
    if (g_audioQueue) xQueueSend(g_audioQueue, &stopCmd, 0);
    uint32_t t0 = millis();
    while (g_audioPhase != AP_IDLE && millis() - t0 < 1000) delay(10);
    digitalWrite(PAY_AUDIO_CTRL, LOW);
    uint32_t maxSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (Update.begin(maxSpace)) {
      s_otaBegun = true;
    } else {
      Serial.printf("[WEB] Update.begin failed: %s\n", Update.errorString());
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (s_otaBegun && Update.write(up.buf, up.currentSize) != up.currentSize) {
      Serial.printf("[WEB] Update.write failed: %s\n", Update.errorString());
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (s_otaBegun) {
      if (Update.end(true)) Serial.printf("[WEB] update ok, %u bytes\n", (unsigned)up.totalSize);
      else Serial.printf("[WEB] Update.end failed: %s\n", Update.errorString());
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (s_otaBegun) Update.abort();
    // 音频已停、功放已关、g_otaActive 已置位，中断后没有安全恢复路径：直接重启回到干净状态
    Serial.println("[WEB] upload aborted, restart to recover");
    delay(300);
    ESP.restart();
  }
}

void webUpdateDone() {
  if (!s_otaAuthed) {
    g_server.requestAuthentication(BASIC_AUTH, "PayBoxA2", "Login required");
    return;
  }
  s_otaStartMs = 0;
  if (s_otaBegun && !Update.hasError()) {
    Serial.println("[WEB] firmware update done, restarting");
    webSendMsg("升级成功，设备正在重启…", true);
    delay(1000);
    ESP.restart();
  }
  // 失败时同样必须重启：上传开始时已停音频、关功放、置位 g_otaActive，
  // 不重启的话收音机会一直无声且看门狗被屏蔽。
  String why = s_otaBegun ? String(Update.errorString()) : String("未授权或空间不足");
  Serial.printf("[WEB] firmware update failed: %s, restarting\n", why.c_str());
  webSendMsg("升级失败：" + why + "。设备将重启回到收音机，可重新上传。", false);
  delay(1500);
  ESP.restart();
}

// 网页升级卡住（客户端中途断网、既不完成也不中断）的兜底：v12 起只记日志、不重启
void webOtaGuard(uint32_t ms) {
  if (g_otaActive && s_otaStartMs && ms - s_otaStartMs > WEB_OTA_STALL_MS) {
    static uint32_t lastWarnMs = 0;
    if (ms - lastWarnMs > 10000) {
      lastWarnMs = ms;
      Serial.println("[WEB] web OTA stalled >2min (no restart)");
    }
  }
}

// ---------- 门户状态与屏幕指引 ----------
void portalStatus(const char *msg) {
  strncpy(g_portalStatus, msg ? msg : "", sizeof(g_portalStatus) - 1);
  g_portalStatus[sizeof(g_portalStatus) - 1] = 0;
  if (!g_portalMode) return;
  tft.fillRect(8, 148, 304, 24, C_BG);
  tft.setTextDatum(top_left);
  tft.setTextColor(C_DOT, C_BG);
  tft.drawString(g_portalStatus, 12, 150, FONT16);
}

void portalDraw() {
  tft.fillScreen(C_BG);
  tft.setTextDatum(top_left);
  tft.setTextColor(C_NAME, C_BG);
  tft.drawString("WiFi 配网模式", 12, 10, FONT16);
  tft.setTextColor(C_DOT, C_BG);
  tft.drawString(g_portalSsid, 12, 40, FONT16);
  char line[48];
  snprintf(line, sizeof(line), "密码: %s", g_portalPass);
  tft.setTextColor(C_NAME, C_BG);
  tft.drawString(line, 12, 62, FONT16);
  tft.setTextColor(C_MUTED, C_BG);
  tft.drawString("手机连上该热点后自动弹窗", 12, 92, FONT16);
  tft.drawString("或浏览器打开 192.168.4.1", 12, 114, FONT16);
  tft.drawString("长按 REFRESH 键 3 秒退出", 12, 212, FONT16);
  portalStatus("等待手机连接…");
}

void webStartServer() {
  if (g_serverStarted) return;
  g_server.on("/", HTTP_GET, []() {
    if (!webAuth()) return;
    g_server.send_P(200, "text/html; charset=utf-8", WEB_PAGE_HTML);
  });
  g_server.on("/status", HTTP_GET, []() {
    if (!webAuth()) return;
    webSendStatus();
  });
  g_server.on("/scan", HTTP_GET, []() {
    if (!webAuth()) return;
    webSendScan();
  });
  // v13.4 诊断：裸 TCP 下载测速（定位"设备下载到底慢不慢"）
  g_server.on("/probe", HTTP_GET, []() {
    if (!webAuth()) return;
    webHandleProbe();
  });
  // v13.10：纯文本诊断页（不用翻 /status 的 JSON），浏览器打开 http://设备IP/diag 即可看
  g_server.on("/diag", HTTP_GET, []() {
    if (!webAuth()) return;
    String t = "fw="; t += FW_VERSION; t += "\n";
    t += "station="; t += String(curIndex + 1); t += "/"; t += String((int)radios.size()); t += "\n";
    t += "phase="; t += String((int)g_audioPhase);
    t += " buf="; t += String((unsigned)g_bufFilled);
    t += " stalls="; t += String((unsigned)g_stallReconnects);
    t += " heap="; t += String(ESP.getFreeHeap());
    t += " max="; t += String(ESP.getMaxAllocHeap()); t += "\n";
    // v13.14：HLS 逐段播放状态（mode=on/off segs=已播分段 refetch=重拉列表次数 err=失败）
    t += "hls="; t += (g_hlsMode ? "on" : "off");
    t += " segs="; t += String((unsigned)g_hlsSegs);
    t += " refetch="; t += String((unsigned)g_hlsRefetch);
    t += " err="; t += String((unsigned)g_hlsErr);
    t += " sw="; t += String((unsigned)g_hlsLastSwitchMs);
    t += " swmax="; t += String((unsigned)g_hlsMaxSwitchMs); t += "\n";
    t += "info="; t += String(g_lastInfo); t += "\n";
    g_server.send(200, "text/plain; charset=utf-8", t);
  });
  // v11.2：远程换台（诊断用，仍要 Basic Auth）——电脑上点一下就能让设备切台，再看 /status
  g_server.on("/next", HTTP_ANY, []() {
    if (!webAuth()) return;
    playNext(1);
    g_server.send(200, "application/json", "{\"ok\":true}");
  });
  g_server.on("/wifi", HTTP_POST, []() {
    if (!webAuth()) return;
    webHandleWifi();
  });
  g_server.on("/forget", HTTP_POST, []() {
    if (!webAuth()) return;
    webHandleForget();
  });
  g_server.on("/pass", HTTP_POST, []() {
    if (!webAuth()) return;
    webHandlePass();
  });
  g_server.on("/reboot", HTTP_POST, []() {
    if (!webAuth()) return;
    webHandleReboot();
  });
  // v13：网页上传固件接口已移除——实测它会让设备 PANIC 崩溃重启（内存吃紧时 Update 流式写入失败）。
  // 在线升级只保留 ArduinoOTA（端口 3232），且升级期间循环会停掉所有刷屏，传输很快。
  g_server.onNotFound([]() {
    if (g_portalMode) {  // captive portal：任何探测地址都重定向到门户首页
      g_server.sendHeader("Location", "http://192.168.4.1/", true);
      g_server.send(302, "text/plain", "");
      return;
    }
    if (!webAuth()) return;
    g_server.send(404, "text/plain", "not found");
  });
  g_server.begin();
  g_serverStarted = true;
  if (g_portalMode) {
    Serial.printf("[WEB] portal ready: http://%s/ (AP %s)\n",
                  WiFi.softAPIP().toString().c_str(), g_portalSsid);
  } else {
    // v12.2：不再起 mDNS（Windows 上解析不了 paybox-radio.local，还白占内存）；用屏幕上的 IP 访问
    Serial.printf("[WEB] backend ready: http://%s/ (user %s)\n",
                  WiFi.localIP().toString().c_str(), g_webUser);
  }
}

// 打开 AP 配网门户。manual=true 表示由按键触发（带 5 分钟无操作超时）；
// 开机连不上时 manual=false，一直等到配成功为止。
void portalStart(bool manual) {
  if (g_portalMode) return;
  // v13.13：配网热点固定叫 "A2"（原来是 PayBoxA2-Setup-XXXXXX，太长且带 MAC 难输入/易输错）
  strncpy(g_portalSsid, "A2", sizeof(g_portalSsid) - 1);
  g_portalSsid[sizeof(g_portalSsid) - 1] = 0;
  strncpy(g_portalPass, PORTAL_AP_PASS, sizeof(g_portalPass) - 1);  // 纯数字固定密码 12345678
  g_portalPass[sizeof(g_portalPass) - 1] = 0;
  g_portalMode = true;
  g_portalManual = manual;
  g_portalActivityMs = millis();
  WiFi.mode(WIFI_MODE_APSTA);  // AP+STA：门户期间仍可扫描并实测连接目标 WiFi
  bool apOk = WiFi.softAP(g_portalSsid, g_portalPass);
  g_dns.start(53, "*", WiFi.softAPIP());
  webStartServer();
  portalDraw();
  // 串口不打印热点明文密码（密码显示在设备屏幕上即可）
  Serial.printf("[WEB] portal started (%s): AP=%s apStart=%s url=http://%s/\n",
                manual ? "manual" : "boot", g_portalSsid, apOk ? "OK" : "FAIL",
                WiFi.softAPIP().toString().c_str());
}

// ---------- loop 侧调用 ----------
void webLoop() {
  if (g_serverStarted) g_server.handleClient();
  webOtaGuard(millis());
}

void webPortalLoop(uint32_t ms) {
  g_dns.processNextRequest();
  if (g_serverStarted) g_server.handleClient();
  webOtaGuard(ms);
  if (g_portalManual && ms - g_portalActivityMs > PORTAL_MANUAL_TIMEOUT_MS) {
    Serial.println("[WEB] manual portal idle 5min, restart");
    delay(200);
    ESP.restart();
  }
  static uint32_t lastHb = 0;
  if (ms - lastHb > 10000) {
    lastHb = ms;
    Serial.printf("[hb-portal] ap=%s clients=%d sta=%d ip=%s heap=%u\n", g_portalSsid,
                  (int)WiFi.softAPgetStationNum(), (int)WiFi.status(),
                  WiFi.softAPIP().toString().c_str(), ESP.getFreeHeap());
  }
}

// 长按 REFRESH 3 秒：正常模式 → 手动开配网门户；门户模式 → 退出（重启回到收音机）
void webPollRefreshLongPress(uint32_t ms) {
  static uint32_t downSince = 0;
  static bool fired = false;
  bool down = digitalRead(PAY_KEY_REFRESH) == LOW;  // 按键低有效（与 OneButton 一致）
  if (!down) {
    downSince = 0;
    fired = false;
    return;
  }
  if (downSince == 0) downSince = ms;
  if (!fired && ms - downSince >= 3000) {
    fired = true;
    if (g_portalMode) {
      Serial.println("[WEB] REFRESH held 3s -> exit portal, restart");
      delay(200);
      ESP.restart();
    } else {
      Serial.println("[WEB] REFRESH held 3s -> enter manual portal");
      portalStart(true);
    }
  }
}

#endif  // __WEBCFG_H__
