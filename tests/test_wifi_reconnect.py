"""Compile actual firmware scan/connection code against a driver simulation."""
from pathlib import Path
import subprocess
import tempfile

source = Path("src/main.cpp").read_text()
start = source.index("// 只由主循环管理连接")
end = source.index("// ---------------- 入口 ----------------", start)
logic = source[start:end]
harness = r'''
#include <cassert>
#include <cstdint>
#include <string>
#include <vector>
#include <iostream>
struct String : std::string {
  using std::string::string;
  using std::string::operator=;
  bool isEmpty() const { return empty(); }
};
struct WifiProfile { String ssid, pass; };
WifiProfile cfgWifi[2] = {{"Home", "home-pass"}, {"Phone", "phone-pass"}};
uint32_t now = 0;
uint32_t millis() { return now; }
const int WL_CONNECTED=3, WIFI_SCAN_RUNNING=-1, WIFI_SCAN_FAILED=-2;
const int WIFI_SCANNING_BIT=1, WIFI_SCAN_DONE_BIT=2, WIFI_SCAN_TYPE_ACTIVE=0, ESP_OK=0;
using esp_err_t = int;
struct wifi_scan_config_t {
  uint8_t *ssid, *bssid;
  uint8_t channel;
  bool show_hidden;
  int scan_type;
  struct { struct { uint32_t min, max; } active; } scan_time;
  uint8_t home_chan_dwell_time;
};
int scanBits=0, startError=ESP_OK, scanStarts=0, scanStops=0, scanDeletes=0;
class WiFiGenericClass {
 public: static int getStatusBits() { return scanBits; }
 protected:
  static void setStatusBits(int b) { scanBits |= b; }
  static void clearStatusBits(int b) { scanBits &= ~b; }
};
class WiFiScanClass {
 protected:
  static bool _scanAsync;
  static uint32_t _scanStarted, _scanTimeout;
 public:
  static void resetScanClock() { _scanStarted=0; _scanTimeout=2400; }
  static uint32_t timeout() { return _scanTimeout; }
  static bool expired() { return _scanStarted && uint32_t(now-_scanStarted)>_scanTimeout; }
};
bool WiFiScanClass::_scanAsync=false;
uint32_t WiFiScanClass::_scanStarted=0, WiFiScanClass::_scanTimeout=2400;
struct FakeWiFi {
  bool connected=false;
  String current;
  std::vector<String> attempts, results;
  int scanResult=WIFI_SCAN_RUNNING;
  int status() { return connected ? WL_CONNECTED : 0; }
  String SSID() { return current; }
  String SSID(int i) { return results.at(i); }
  void disconnect() { connected=false; }
  void begin(const char *ssid, const char *) { attempts.push_back(ssid); }
  int scanComplete() {
    if (WiFiScanClass::expired()) return WIFI_SCAN_FAILED;
    return scanResult;
  }
  void scanDelete() { ++scanDeletes; scanBits &= ~WIFI_SCAN_DONE_BIT; }
} WiFi;
int esp_wifi_scan_start(wifi_scan_config_t *c, bool block) {
  assert(!block && !c->ssid && !c->bssid && c->channel==0 && c->show_hidden);
  assert(c->scan_type==WIFI_SCAN_TYPE_ACTIVE);
  assert(c->scan_time.active.min==40 && c->scan_time.active.max==80);
  assert(c->home_chan_dwell_time==30);
  assert(scanBits & WIFI_SCANNING_BIT);
  assert(WiFiScanClass::timeout()==15000);
  ++scanStarts; return startError;
}
void esp_wifi_scan_stop() { ++scanStops; }
void completeScan(std::vector<String> results) {
  WiFi.results=results; WiFi.scanResult=results.size();
  scanBits=WIFI_SCAN_DONE_BIT; WiFiScanClass::resetScanClock();
}
'''
cases = r'''
void reset() {
  now=0; WiFi=FakeWiFi{}; scanBits=0; startError=ESP_OK;
  scanStarts=scanStops=scanDeletes=0; WiFiScanClass::resetScanClock();
  cfgWifi[0]={"Home","home-pass"}; cfgWifi[1]={"Phone","phone-pass"};
  wifiAttempt=-1; wifiAttemptAt=0; priorityCheckAt=0; priorityScanRunning=false;
}
void connect(const char *ssid) { WiFi.connected=true; WiFi.current=ssid; }
int main() {
  reset(); maintainWifi(); assert(WiFi.attempts.back()=="Home");
  now=19999; maintainWifi(); assert(WiFi.attempts.size()==1);
  now=20000; maintainWifi(); assert(WiFi.attempts.back()=="Phone");
  connect("Phone"); maintainWifi();
  now+=PRIORITY_CHECK_MS-1; maintainWifi(); assert(scanStarts==0);
  ++now; maintainWifi(); assert(scanStarts==1 && WiFi.connected);
  // A background scan lasting longer than the old 2.4s deadline must stay alive.
  now+=3000; maintainWifi(); assert(priorityScanRunning && WiFi.connected);
  completeScan({"Other","Home"}); maintainWifi();
  assert(WiFi.attempts.back()=="Home" && !WiFi.connected);
  // Failed authentication restores the hotspot, then waits a full interval.
  now+=20000; maintainWifi(); assert(WiFi.attempts.back()=="Phone");
  connect("Phone"); maintainWifi();
  now+=PRIORITY_CHECK_MS-1; maintainWifi(); assert(scanStarts==1);
  ++now; WiFi.scanResult=WIFI_SCAN_RUNNING; maintainWifi(); assert(scanStarts==2);
  completeScan({"Home"}); maintainWifi(); connect("Home"); maintainWifi();
  now+=PRIORITY_CHECK_MS*2; maintainWifi(); assert(scanStarts==2);
  // No home result: hotspot association must remain untouched.
  reset(); connect("Phone"); now=PRIORITY_CHECK_MS; maintainWifi();
  completeScan({"Other"}); maintainWifi();
  assert(WiFi.connected && WiFi.attempts.empty() && !priorityScanRunning);
  // Driver start failure never disconnects or leaves scanning bits stuck.
  now+=PRIORITY_CHECK_MS; startError=1; maintainWifi();
  assert(WiFi.connected && WiFi.attempts.empty() && !priorityScanRunning && scanBits==0);
  // Watchdog cancels a lost completion event and allows a later scan.
  now+=PRIORITY_CHECK_MS; startError=ESP_OK; WiFi.scanResult=WIFI_SCAN_RUNNING; maintainWifi();
  now+=15001; maintainWifi();
  assert(WiFi.connected && WiFi.attempts.empty() && !priorityScanRunning && scanBits==0);
  now+=PRIORITY_CHECK_MS; maintainWifi(); assert(priorityScanRunning);
  stopPriorityScan(); assert(!priorityScanRunning && scanBits==0);
  // A backup dropout cancels scans and immediately tries primary.
  now+=PRIORITY_CHECK_MS; maintainWifi(); WiFi.connected=false; maintainWifi();
  assert(WiFi.attempts.back()=="Home" && !priorityScanRunning);
  now+=20000; maintainWifi(); now+=20000; assert(!maintainWifi());
  reset(); cfgWifi[1]={}; maintainWifi(); now=20000; assert(!maintainWifi());
  reset(); connect("Phone"); priorityCheckAt=UINT32_MAX-1000;
  now=priorityCheckAt+PRIORITY_CHECK_MS-1; maintainWifi(); assert(scanStarts==0);
  ++now; maintainWifi(); assert(scanStarts==1);
  reset(); wifiAttempt=0; connect("Phone"); now=100; maintainWifi(); assert(wifiAttempt==0);
  std::cout << "Background scan parameters, deadline, failure recovery and failback tests passed\n";
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path / "wifi.cpp").write_text(harness + logic + cases)
    subprocess.run(["g++", "-std=c++11", "-Wall", "-Wextra", "-Werror",
                    str(path / "wifi.cpp"), "-o", str(path / "wifi-test")], check=True)
    subprocess.run([str(path / "wifi-test")], check=True)
