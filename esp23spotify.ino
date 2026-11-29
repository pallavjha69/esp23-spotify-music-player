#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <ArduinoJson.h>
#include <TJpg_Decoder.h>
#include <base64.h>

// ================= USER SETTINGS =================
const char* WIFI_SSID = "enter wifi ssid";
const char* WIFI_PASS = "enter wifi password";

const char* CLIENT_ID     = "enter your spotify client id";
const char* CLIENT_SECRET = "enter your spotift client secret";
const char* REFRESH_TOKEN = "enter your spotify refresh token";


#define LANDSCAPE_ROT 1
#define PORTRAIT_ROT  0

// Touch calibration 
int TOUCH_X_MIN = 300, TOUCH_X_MAX = 3800;
int TOUCH_Y_MIN = 300, TOUCH_Y_MAX = 3800;

const unsigned long POLL_MS = 2500;   
// ==================================================

#define XPT2046_IRQ  36
#define XPT2046_MOSI 32
#define XPT2046_MISO 39
#define XPT2046_CLK  25
#define XPT2046_CS   33
SPIClass touchSPI = SPIClass(VSPI);
XPT2046_Touchscreen ts(XPT2046_CS, XPT2046_IRQ);
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite titleSpr = TFT_eSprite(&tft);
Preferences prefs;

// ---------- layout (positions of everything, per orientation) ----------
struct Layout {
  int W, H, artX, artY, textX, textW, titleY, artistY, albumY;
  int barX, barY, barW, timeY, ctrlY, rotX, rotY, step;
  int ctrlX[5];
  int clrX, clrY, clrW, clrH;
};
Layout lay;
bool landscape = true;
int rotNow = 1;

void computeLayout() {
  if (landscape) {
    lay.W = 320; lay.H = 240;
    lay.artX = 10; lay.artY = 10;
    lay.textX = 172; lay.textW = 138;
    lay.titleY = 34; lay.artistY = 68; lay.albumY = 90;
    lay.barX = 12; lay.barY = 172; lay.barW = 296; lay.timeY = 180;
    lay.ctrlY = 218; lay.rotX = 286; lay.rotY = 6; lay.step = 64;
    int cx[5] = {32, 96, 160, 224, 288};
    for (int i = 0; i < 5; i++) lay.ctrlX[i] = cx[i];
    lay.clrX = 168; lay.clrY = 28; lay.clrW = 152; lay.clrH = 84;
  } else {
    lay.W = 240; lay.H = 320;
    lay.artX = 45; lay.artY = 24;
    lay.textX = 8; lay.textW = 224;
    lay.titleY = 180; lay.artistY = 210; lay.albumY = 230;
    lay.barX = 12; lay.barY = 254; lay.barW = 216; lay.timeY = 262;
    lay.ctrlY = 300; lay.rotX = 202; lay.rotY = 4; lay.step = 48;
    int cx[5] = {24, 72, 120, 168, 216};
    for (int i = 0; i < 5; i++) lay.ctrlX[i] = cx[i];
    lay.clrX = 0; lay.clrY = 176; lay.clrW = 240; lay.clrH = 72;
  }
}

// ---------- colours (background follows the album art) ----------
int bgR = 24, bgG = 24, bgB = 28;
uint16_t C_BG, C_TRACK, C_SUB, C_ACCENT;

uint16_t lighten(float t) {
  return tft.color565((uint8_t)(bgR + (255 - bgR) * t),
                      (uint8_t)(bgG + (255 - bgG) * t),
                      (uint8_t)(bgB + (255 - bgB) * t));
}
void setBG(int r, int g, int b) {
  bgR = r; bgG = g; bgB = b;
  C_BG = tft.color565(r, g, b);
  C_TRACK = lighten(0.30f);
  C_SUB = lighten(0.75f);
  C_ACCENT = lighten(0.62f);
}

// ---------- shared data between network task and screen ----------
struct NowData {
  bool active, isPlaying, shuffle;
  int volume;
  long progressMs, durationMs;
  char title[100], artist[80], album[80];
};
NowData shared, cur;
volatile bool dataReady = false;
uint8_t* sharedArt = nullptr;
size_t sharedArtLen = 0;
uint8_t sharedArtScale = 2;
SemaphoreHandle_t mtx;
volatile int cmdCode = 0, cmdArg = 0;

void sendCmd(int code, int arg) { cmdArg = arg; cmdCode = code; }

// =====================================================================
//                   
// =====================================================================
String accessToken = "";
unsigned long tokenAt = 0;
const unsigned long TOKEN_LIFETIME_MS = 50UL * 60UL * 1000UL;
String lastArtUrl = "";

bool refreshToken() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  https.begin(client, "https://accounts.spotify.com/api/token");
  String credentials = String(CLIENT_ID) + ":" + String(CLIENT_SECRET);
  https.addHeader("Authorization", "Basic " + base64::encode(credentials));
  https.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int status = https.POST("grant_type=refresh_token&refresh_token=" + String(REFRESH_TOKEN));
  bool ok = false;
  if (status == 200) {
    DynamicJsonDocument doc(1536);
    deserializeJson(doc, https.getString());
    accessToken = doc["access_token"].as<String>();
    tokenAt = millis();
    ok = accessToken.length() > 0;
  }
  https.end();
  return ok;
}

int spotifyCommand(bool isPut, const String &path) {
  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient https;
    https.begin(client, String("https://api.spotify.com") + path);
    https.addHeader("Authorization", "Bearer " + accessToken);
    https.addHeader("Content-Type", "application/json");
    int code = isPut ? https.PUT("{}") : https.POST("{}");
    https.end();
    if (code != 401) return code;
    if (!refreshToken()) return code;
  }
  return -1;
}

void execCommand(int c, int a) {
  if (accessToken.length() == 0 && !refreshToken()) return;
  switch (c) {
    case 1: spotifyCommand(false, "/v1/me/player/previous"); break;
    case 2: spotifyCommand(false, "/v1/me/player/next"); break;
    case 3: spotifyCommand(true, "/v1/me/player/play"); break;
    case 4: spotifyCommand(true, "/v1/me/player/pause"); break;
    case 5: spotifyCommand(true, String("/v1/me/player/shuffle?state=") + (a ? "true" : "false")); break;
    case 6: spotifyCommand(true, String("/v1/me/player/volume?volume_percent=") + String(a)); break;
  }
}

uint8_t* downloadArt(const char* url, size_t &lenOut) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  https.begin(client, url);
  int code = https.GET();
  uint8_t* buf = nullptr;
  if (code == 200) {
    int len = https.getSize();
    if (len > 0 && len < 90000) {
      buf = (uint8_t*)malloc(len);
      if (buf) {
        WiFiClient* stream = https.getStreamPtr();
        int got = 0;
        unsigned long last = millis();
        while (got < len && millis() - last < 4000) {
          int n = stream->readBytes(buf + got, len - got);
          if (n > 0) { got += n; last = millis(); }
        }
        if (got < len) { free(buf); buf = nullptr; }
        else lenOut = len;
      }
    }
  }
  https.end();
  return buf;
}

void pollOnce() {
  if (accessToken.length() == 0 || millis() - tokenAt > TOKEN_LIFETIME_MS) {
    if (!refreshToken()) return;
  }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient https;
  https.begin(client, //"api link from spotify");
  https.addHeader("Authorization", "Bearer " + accessToken);
  int status = https.GET();

  NowData d;
  memset(&d, 0, sizeof(d));
  char artUrl[200];
  artUrl[0] = 0;
  int artW = 0;
  bool ok = false;

  if (status == 200) {
    StaticJsonDocument<512> filter;
    filter["is_playing"] = true;
    filter["progress_ms"] = true;
    filter["shuffle_state"] = true;
    filter["device"]["volume_percent"] = true;
    filter["item"]["name"] = true;
    filter["item"]["duration_ms"] = true;
    filter["item"]["artists"][0]["name"] = true;
    filter["item"]["album"]["name"] = true;
    filter["item"]["album"]["images"][0]["url"] = true;
    filter["item"]["album"]["images"][0]["width"] = true;

    DynamicJsonDocument doc(6144);
    DeserializationError err = deserializeJson(doc, https.getStream(),
                                               DeserializationOption::Filter(filter));
    if (!err) {
      d.active = !doc["item"].isNull();
      d.isPlaying = doc["is_playing"] | false;
      d.shuffle = doc["shuffle_state"] | false;
      d.volume = doc["device"]["volume_percent"] | -1;
      d.progressMs = doc["progress_ms"] | 0;
      d.durationMs = doc["item"]["duration_ms"] | 1;
      strlcpy(d.title, doc["item"]["name"] | "", sizeof(d.title));
      strlcpy(d.artist, doc["item"]["artists"][0]["name"] | "", sizeof(d.artist));
      strlcpy(d.album, doc["item"]["album"]["name"] | "", sizeof(d.album));

    
      JsonArray imgs = doc["item"]["album"]["images"];
      int best = -1, bestDiff = 100000;
      for (size_t i = 0; i < imgs.size(); i++) {
        int w = imgs[i]["width"] | 0;
        int diff = abs(w - 300);
        if (diff < bestDiff) { bestDiff = diff; best = (int)i; artW = w; }
      }
      if (best >= 0) strlcpy(artUrl, imgs[best]["url"] | "", sizeof(artUrl));
      ok = true;
    }
  } else if (status == 204) {
    d.active = false;
    ok = true;
  } else if (status == 401) {
    accessToken = "";
  }
  https.end();
  if (!ok) return;

  uint8_t* newArt = nullptr;
  size_t newLen = 0;
  uint8_t sc = 2;
  if (d.active && artUrl[0] && lastArtUrl != artUrl) {
    newArt = downloadArt(artUrl, newLen);
    if (newArt) {
      lastArtUrl = artUrl;
      sc = (artW >= 500) ? 4 : ((artW >= 250) ? 2 : 1);
    }
  }

  xSemaphoreTake(mtx, portMAX_DELAY);
  if (newArt) {
    if (sharedArt) free(sharedArt);
    sharedArt = newArt; sharedArtLen = newLen; sharedArtScale = sc;
  }
  shared = d;
  dataReady = true;
  xSemaphoreGive(mtx);
}

void netTask(void* param) {
  unsigned long nextPoll = 0;
  for (;;) {
    if (cmdCode != 0) {
      int c = cmdCode, a = cmdArg;
      cmdCode = 0;
      execCommand(c, a);
      nextPoll = millis() + 800;   
    }
    if (millis() >= nextPoll) {
      pollOnce();
      nextPoll = millis() + POLL_MS;
    }
    vTaskDelay(pdMS_TO_TICKS(40));
  }
}

// =====================================================================
//                   
// =====================================================================
uint8_t* curArt = nullptr;
size_t curArtLen = 0;
uint8_t curArtScale = 2;
int artDW = 150, artDH = 150;
uint32_t sumR = 0, sumG = 0, sumB = 0, cnt = 0;

bool idle = true, gotFirst = false, volMode = false;
long progBase = 0;
unsigned long progStamp = 0;
long lastSec = -1;


bool tjpgOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bmp) {
  if (y >= tft.height()) return false;
  uint32_t n = (uint32_t)w * h;
  for (uint32_t i = 0; i < n; i += 2) {
    uint16_t c = bmp[i];
    sumR += (c >> 11) & 0x1F;
    sumG += (c >> 5) & 0x3F;
    sumB += c & 0x1F;
    cnt++;
  }
  tft.pushImage(x, y, w, h, bmp);
  return true;
}

void drawArt() {
  sumR = sumG = sumB = cnt = 0;
  TJpgDec.setJpgScale(curArtScale);
  TJpgDec.drawJpg(lay.artX, lay.artY, curArt, curArtLen);
  uint16_t iw = 0, ih = 0;
  TJpgDec.getJpgSize(&iw, &ih, curArt, curArtLen);
  artDW = iw / curArtScale;
  artDH = ih / curArtScale;
  if (artDW <= 0 || artDW > lay.W) artDW = 150;
  if (artDH <= 0 || artDH > lay.H) artDH = 150;
}

void applyArtColors() {
  if (cnt == 0) return;
  float r = (float)sumR / cnt * 255.0f / 31.0f;
  float g = (float)sumG / cnt * 255.0f / 63.0f;
  float b = (float)sumB / cnt * 255.0f / 31.0f;
  float l = 0.299f * r + 0.587f * g + 0.114f * b;
  r = l + (r - l) * 1.35f;              
  g = l + (g - l) * 1.35f;
  b = l + (b - l) * 1.35f;
  float l2 = 0.299f * r + 0.587f * g + 0.114f * b;
  if (l2 < 6) { r = g = b = 28; }
  else {
    float k = constrain(l2, 38.0f, 92.0f) / l2;   
    r *= k; g *= k; b *= k;
  }
  setBG(constrain((int)r, 0, 255), constrain((int)g, 0, 255), constrain((int)b, 0, 255));
}

void fillAround(int x, int y, int w, int h, uint16_t c) {
  if (x + w > lay.W) w = lay.W - x;
  if (y + h > lay.H) h = lay.H - y;
  tft.fillRect(0, 0, lay.W, y, c);
  tft.fillRect(0, y + h, lay.W, lay.H - (y + h), c);
  tft.fillRect(0, y, x, h, c);
  tft.fillRect(x + w, y, lay.W - (x + w), h, c);
}

// ---------- scrolling title ----------
char titleText[100] = "";
int titleW = 0, titleOff = 0;
bool titleScrolls = false, titleSprOk = false;
unsigned long titleNext = 0;

void setupTitleSprite() {
  titleSpr.deleteSprite();
  titleSpr.setColorDepth(16);
  titleSprOk = (titleSpr.createSprite(lay.textW, 28) != nullptr);
  if (titleSprOk) {
    titleSpr.setTextFont(4);
    titleSpr.setTextDatum(TL_DATUM);
  }
}

String fitText(const String &s, int maxW) {
  if (tft.textWidth(s) <= maxW) return s;
  String t = s;
  while (t.length() > 1 && tft.textWidth(t + "...") > maxW) t.remove(t.length() - 1);
  return t + "...";
}

void drawTitleFrame() {
  if (titleSprOk) {
    titleSpr.fillSprite(C_BG);
    titleSpr.setTextColor(TFT_WHITE, C_BG);
    if (!titleScrolls) {
      titleSpr.drawString(titleText, 0, 0);
    } else {
      titleSpr.drawString(titleText, -titleOff, 0);
      titleSpr.drawString(titleText, -titleOff + titleW + 40, 0);
    }
    titleSpr.pushSprite(lay.textX, lay.titleY);
  } else {
    tft.setTextFont(4);
    tft.setTextColor(TFT_WHITE, C_BG);
    tft.setTextDatum(TL_DATUM);
    tft.drawString(fitText(String(titleText), lay.textW), lay.textX, lay.titleY);
  }
}

void resetTitle() {
  strlcpy(titleText, cur.title, sizeof(titleText));
  if (titleSprOk) { titleSpr.setTextFont(4); titleW = titleSpr.textWidth(titleText); }
  else { tft.setTextFont(4); titleW = tft.textWidth(titleText); }
  titleScrolls = titleSprOk && titleW > lay.textW;
  titleOff = 0;
  titleNext = millis() + 1500;   // pause before scrolling starts
  drawTitleFrame();
}

void updateTitle() {
  if (!titleScrolls || millis() < titleNext) return;
  titleOff += 2;
  if (titleOff >= titleW + 40) { titleOff = 0; titleNext = millis() + 1500; }
  else titleNext = millis() + 30;
  drawTitleFrame();
}

// ---------- icons ----------
void iconPlay(int cx, int cy, uint16_t c)  { tft.fillTriangle(cx - 6, cy - 9, cx - 6, cy + 9, cx + 9, cy, c); }
void iconPause(int cx, int cy, uint16_t c) { tft.fillRect(cx - 7, cy - 9, 5, 18, c); tft.fillRect(cx + 2, cy - 9, 5, 18, c); }
void iconNext(int cx, int cy, uint16_t c)  { tft.fillTriangle(cx - 9, cy - 8, cx - 9, cy + 8, cx + 3, cy, c); tft.fillRect(cx + 5, cy - 8, 3, 16, c); }
void iconPrev(int cx, int cy, uint16_t c)  { tft.fillTriangle(cx + 9, cy - 8, cx + 9, cy + 8, cx - 3, cy, c); tft.fillRect(cx - 8, cy - 8, 3, 16, c); }
void iconShuffle(int cx, int cy, uint16_t c) {
  for (int o = 0; o < 2; o++) {
    tft.drawLine(cx - 11, cy + 5 + o, cx - 5, cy + 5 + o, c);
    tft.drawLine(cx - 5, cy + 5 + o, cx + 3, cy - 5 + o, c);
    tft.drawLine(cx + 3, cy - 5 + o, cx + 7, cy - 5 + o, c);
    tft.drawLine(cx - 11, cy - 5 + o, cx - 5, cy - 5 + o, c);
    tft.drawLine(cx - 5, cy - 5 + o, cx + 3, cy + 5 + o, c);
    tft.drawLine(cx + 3, cy + 5 + o, cx + 7, cy + 5 + o, c);
  }
  tft.fillTriangle(cx + 7, cy - 9, cx + 7, cy - 1, cx + 12, cy - 5, c);
  tft.fillTriangle(cx + 7, cy + 1, cx + 7, cy + 9, cx + 12, cy + 5, c);
}
void iconVolume(int cx, int cy, uint16_t c) {
  tft.fillRect(cx - 11, cy - 3, 4, 7, c);
  tft.fillTriangle(cx - 7, cy - 3, cx - 1, cy - 8, cx - 1, cy + 8, c);
  tft.fillTriangle(cx - 7, cy - 3, cx - 7, cy + 4, cx - 1, cy + 8, c);
  tft.drawCircleHelper(cx + 1, cy, 6, 0x6, c);
  tft.drawCircleHelper(cx + 1, cy, 10, 0x6, c);
}

void drawRotateIcon() {
  tft.fillRect(lay.rotX - 6, 0, lay.W - (lay.rotX - 6), 32, C_BG);
  int cx = lay.rotX + 12, cy = lay.rotY + 10;
  int w = landscape ? 12 : 20, h = landscape ? 20 : 12;   // shows the orientation you'll switch TO
  tft.drawRoundRect(cx - w / 2, cy - h / 2, w, h, 2, C_SUB);
  tft.fillTriangle(cx + w / 2 + 3, cy - 3, cx + w / 2 + 3, cy + 3, cx + w / 2 + 7, cy, C_SUB);
}

void drawControls() {
  tft.fillRect(0, lay.ctrlY - 22, lay.W, 44, C_BG);
  iconShuffle(lay.ctrlX[0], lay.ctrlY, cur.shuffle ? C_ACCENT : C_SUB);
  iconPrev(lay.ctrlX[1], lay.ctrlY, TFT_WHITE);
  tft.fillCircle(lay.ctrlX[2], lay.ctrlY, 17, TFT_WHITE);
  if (cur.isPlaying) iconPause(lay.ctrlX[2], lay.ctrlY, C_BG);
  else iconPlay(lay.ctrlX[2] + 1, lay.ctrlY, C_BG);
  iconNext(lay.ctrlX[3], lay.ctrlY, TFT_WHITE);
  iconVolume(lay.ctrlX[4], lay.ctrlY, volMode ? C_ACCENT : TFT_WHITE);
}

long shownProgress() {
  long p = progBase;
  if (cur.isPlaying) p += (long)(millis() - progStamp);
  if (p > cur.durationMs) p = cur.durationMs;
  if (p < 0) p = 0;
  return p;
}

String fmtTime(long ms) {
  long s = ms / 1000;
  char b[12];
  snprintf(b, sizeof(b), "%ld:%02ld", s / 60, s % 60);
  return String(b);
}

void drawProgress() {
  int top = lay.barY - 7;
  tft.fillRect(0, top, lay.W, (lay.timeY + 16) - top, C_BG);
  float frac;
  String left, right;
  if (volMode) {
    frac = cur.volume / 100.0f;
    left = "VOL";
    right = String(cur.volume) + "%";
  } else {
    long sp = shownProgress();
    frac = (float)sp / (float)max(1L, cur.durationMs);
    left = fmtTime(sp);
    right = fmtTime(cur.durationMs);
    lastSec = sp / 1000;
  }
  frac = constrain(frac, 0.0f, 1.0f);
  int fw = (int)(lay.barW * frac);
  tft.fillRoundRect(lay.barX, lay.barY, lay.barW, 4, 2, C_TRACK);
  if (fw > 1) tft.fillRoundRect(lay.barX, lay.barY, fw, 4, 2, volMode ? C_ACCENT : TFT_WHITE);
  tft.fillCircle(lay.barX + fw, lay.barY + 2, 5, TFT_WHITE);
  tft.setTextFont(2);
  tft.setTextColor(C_SUB, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(left, lay.barX, lay.timeY);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(right, lay.barX + lay.barW, lay.timeY);
  tft.setTextDatum(TL_DATUM);
}

void updateProgress() {
  if (idle || volMode) return;
  long s = shownProgress() / 1000;
  if (s != lastSec) drawProgress();
}

void drawTexts() {
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(2);
  tft.setTextColor(C_ACCENT, C_BG);
  tft.drawString(fitText(String(cur.artist), lay.textW), lay.textX, lay.artistY);
  tft.setTextColor(C_SUB, C_BG);
  tft.drawString(fitText(String(cur.album), lay.textW), lay.textX, lay.albumY);
}

void drawIdle() {
  tft.fillScreen(C_BG);
  drawRotateIcon();
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, C_BG);
  tft.drawString(gotFirst ? "Nothing playing" : "Connecting...", lay.W / 2, lay.H / 2 - 10, 4);
  if (gotFirst) {
    tft.setTextColor(C_SUB, C_BG);
    tft.drawString("Play something on Spotify", lay.W / 2, lay.H / 2 + 22, 2);
  }
  tft.setTextDatum(TL_DATUM);
}

void redrawAll() {
  if (idle) { drawIdle(); return; }
  if (curArt) {
    drawArt();
    applyArtColors();
    fillAround(lay.artX, lay.artY, artDW, artDH, C_BG);
  } else {
    tft.fillScreen(C_BG);
  }
  drawRotateIcon();
  drawTexts();
  resetTitle();
  drawProgress();
  drawControls();
}

void applyOrientation() {
  rotNow = landscape ? LANDSCAPE_ROT : PORTRAIT_ROT;
  tft.setRotation(rotNow);
  computeLayout();
  setupTitleSprite();
  redrawAll();
}

void consumeData() {
  if (!dataReady) return;
  NowData d;
  uint8_t* art = nullptr;
  size_t alen = 0;
  uint8_t asc = 2;
  xSemaphoreTake(mtx, portMAX_DELAY);
  d = shared;
  dataReady = false;
  if (sharedArt) { art = sharedArt; alen = sharedArtLen; asc = sharedArtScale; sharedArt = nullptr; }
  xSemaphoreGive(mtx);

  bool wasIdle = idle, firstData = !gotFirst;
  gotFirst = true;
  idle = !d.active;

  if (idle) {
    if (art) free(art);
    if (!wasIdle || firstData) redrawAll();
    return;
  }

  bool trackChanged = strcmp(d.title, cur.title) != 0 || strcmp(d.artist, cur.artist) != 0;
  bool ctlChanged = d.isPlaying != cur.isPlaying || d.shuffle != cur.shuffle;
  int keepVol = cur.volume;
  cur = d;
  if (cur.volume < 0 || volMode) cur.volume = keepVol;
  bool volChanged = cur.volume != keepVol;
  progBase = d.progressMs;
  progStamp = millis();

  if (art) {
    if (curArt) free(curArt);
    curArt = art; curArtLen = alen; curArtScale = asc;
  }

  if (art || wasIdle) {
    redrawAll();
  } else if (trackChanged) {
    tft.fillRect(lay.clrX, lay.clrY, lay.clrW, lay.clrH, C_BG);
    drawTexts();
    resetTitle();
    drawProgress();
    drawControls();
  } else {
    if (ctlChanged || volChanged) drawControls();
    drawProgress();
  }
}

// ---------- touch ----------
bool wasTouched = false, volDirty = false;
unsigned long lastTapMs = 0, volModeUntil = 0, lastSliderDraw = 0;

// Touch always reads in landscape space; convert to the current screen rotation
void touchToScreen(int lx, int ly, int &x, int &y) {
  switch (rotNow) {
    case 0: x = 239 - ly; y = lx; break;
    case 2: x = ly;       y = 319 - lx; break;
    case 3: x = 319 - lx; y = 239 - ly; break;
    default: x = lx;      y = ly; break;
  }
}

void handleTouch() {
  bool t = ts.touched();
  if (!t) {
    if (wasTouched) {
      wasTouched = false;
      if (volDirty) { volDirty = false; sendCmd(6, cur.volume); drawProgress(); }
    }
    return;
  }
  TS_Point p = ts.getPoint();
  int lx = constrain(map(p.x, TOUCH_X_MIN, TOUCH_X_MAX, 0, 320), 0, 319);
  int ly = constrain(map(p.y, TOUCH_Y_MIN, TOUCH_Y_MAX, 0, 240), 0, 239);
  int x, y;
  touchToScreen(lx, ly, x, y);
  bool first = !wasTouched;
  wasTouched = true;

  // dragging the volume slider
  if (volMode && !idle && y >= lay.barY - 16 && y <= lay.barY + 14 &&
      x >= lay.barX - 8 && x <= lay.barX + lay.barW + 8) {
    int v = constrain(map(x, lay.barX, lay.barX + lay.barW, 0, 100), 0, 100);
    if (v != cur.volume) {
      cur.volume = v;
      volDirty = true;
      volModeUntil = millis() + 4000;
      if (millis() - lastSliderDraw > 50) { lastSliderDraw = millis(); drawProgress(); }
    }
    return;
  }

  if (!first || millis() - lastTapMs < 300) return;
  lastTapMs = millis();

  // rotate icon (top-right corner)
  if (x >= lay.rotX - 10 && y <= 36) {
    landscape = !landscape;
    prefs.putBool("land", landscape);
    applyOrientation();
    return;
  }
  if (idle) return;
  if (abs(y - lay.ctrlY) > 24) return;

  int idx = -1;
  for (int i = 0; i < 5; i++) if (abs(x - lay.ctrlX[i]) <= lay.step / 2) idx = i;

  switch (idx) {
    case 0:  // shuffle
      cur.shuffle = !cur.shuffle;
      sendCmd(5, cur.shuffle ? 1 : 0);
      drawControls();
      break;
    case 1:  // previous
      sendCmd(1, 0);
      break;
    case 2:  // play / pause
      progBase = shownProgress();
      progStamp = millis();
      sendCmd(cur.isPlaying ? 4 : 3, 0);
      cur.isPlaying = !cur.isPlaying;
      drawControls();
      break;
    case 3:  // next
      sendCmd(2, 0);
      break;
    case 4:  // volume slider on/off
      volMode = !volMode;
      volModeUntil = millis() + 4000;
      drawControls();
      drawProgress();
      break;
  }
}

// =====================================================================
void setup() {
  Serial.begin(115200);
  prefs.begin("cyd", false);
  landscape = prefs.getBool("land", true);

  tft.init();
  tft.setSwapBytes(true);          
  setBG(24, 24, 28);
  rotNow = landscape ? LANDSCAPE_ROT : PORTRAIT_ROT;
  tft.setRotation(rotNow);
  computeLayout();
  tft.fillScreen(C_BG);

  touchSPI.begin(XPT2046_CLK, XPT2046_MISO, XPT2046_MOSI, XPT2046_CS);
  ts.begin(touchSPI);
  ts.setRotation(1);
  TJpgDec.setCallback(tjpgOutput);

  memset(&cur, 0, sizeof(cur));
  cur.volume = 50;
  cur.durationMs = 1;

  tft.setTextFont(2);
  tft.setTextColor(TFT_WHITE, C_BG);
  tft.setCursor(10, 10);
  tft.println("Connecting WiFi...");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) { delay(300); tft.print("."); }

  mtx = xSemaphoreCreateMutex();
  setupTitleSprite();
  redrawAll();
  xTaskCreatePinnedToCore(netTask, "net", 16384, NULL, 1, NULL, 0);
}

void loop() {
  handleTouch();
  consumeData();
  if (!idle) {
    updateTitle();
    updateProgress();
  }
  if (volMode && !wasTouched && millis() > volModeUntil) {
    volMode = false;
    if (!idle) { drawControls(); drawProgress(); }
  }
  delay(5);
}
