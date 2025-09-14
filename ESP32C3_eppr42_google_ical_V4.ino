// ESP32C3_eppr42_google_ical_V6_fixed.ino
// Streaming ICS parser -> stores per-day NDJSON in SPIFFS (/bydate/YYYY-MM-DD.ndjson)
// Web UI: Refresh awaits response; Update button links to /update (ElegantOTA)

#define ENABLE_GxEPD2_GFX 0
#include <GxEPD2_BW.h>
#include <Adafruit_GFX.h>
#include <SPI.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include <SPIFFS.h>
#include <Preferences.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ESPmDNS.h>
#include <ElegantOTA.h>
#include <Fonts/FreeMonoBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <vector>
#include <WiFiClientSecure.h>
#include <memory>
#include <algorithm>
#include <FS.h>

// ------------------------- DEFAULT CONFIG -------------------------
const char* DEFAULT_WIFI_SSID = "your_ssid";
const char* DEFAULT_WIFI_PASS = "your_pass";

// request WiFi reconnect from main loop (avoid doing reconnect inside HTTP fetch)
volatile bool wifiReconnectRequested = false;
unsigned long wifiReconnectRequestedAt = 0;

// sample default calendar URL (replace)
const char* DEFAULT_CAL_URLS =
"https://calendar.google.com/calendar/ical/xxxx/private-xxxx/basic.ics\n";

const int DEFAULT_REFRESH_MIN = 15;
const int DEFAULT_LOOKAHEAD_DAYS = 30;
const int DEFAULT_MAX_EVENTS = 200;
const int DEFAULT_SUMMARY_CHAR_LIMIT = 22;
const char* DEFAULT_TIMEZONE = "Australia/Sydney";

// AP fallback config
const char* AP_SSID = "CalendarStation_Config";
const char* AP_PASS = "calendar123"; // change if desired

// ------------------------- HARDWARE / DISPLAY -------------------------
const int TOUCH_PIN = 10;

#define EPD_CS   7
#define EPD_DC   1
#define EPD_RST  2
#define EPD_BUSY 3

GxEPD2_BW<GxEPD2_420_GDEY042T81, GxEPD2_420_GDEY042T81::HEIGHT> display(
  GxEPD2_420_GDEY042T81(/*CS=*/ EPD_CS, /*DC=*/ EPD_DC, /*RST=*/ EPD_RST, /*BUSY=*/ EPD_BUSY)
);

// ------------------------- PERSISTENT SETTINGS -------------------------
Preferences preferences;
String wifi_ssid;
String wifi_pass;
String calendarUrlsText; // newline-separated
int REFRESH_INTERVAL_MIN;
int LOOKAHEAD_DAYS;
int MAX_EVENTS;
int SUMMARY_CHAR_LIMIT;
String TZ_STRING;

// ------------------------- SERVER & OTA -------------------------
AsyncWebServer server(80);


// ------------------------- STREAM PARSER STATE -------------------------
// MUST be defined before any function that accepts StreamParserState& or StreamParserState*
struct StreamParserState {
  String lineBuf;        // currently-accumulating line (lines end at '\n')
  String eventBlock;     // accumulated VEVENT block (lines appended here)
  bool inEvent;          // true when inside BEGIN:VEVENT .. END:VEVENT
  size_t curEventSize;   // current size of eventBlock
  size_t maxEventSize;   // safety cap (e.g. 16*1024)
  String sourceUrl;      // optional: source URL for debug
  StreamParserState(size_t maxSize=16*1024) : lineBuf(), eventBlock(), inEvent(false), curEventSize(0), maxEventSize(maxSize), sourceUrl() {}
};


// ------------------------- EVENTS -------------------------
struct Event {
  time_t start;
  time_t end;
  String summary;
  String sourceUrl;
};
Event *events = nullptr;
int eventCount = 0;

time_t lastRefreshTime = 0;
bool lastFetchOk = false;

// Views
enum ViewMode { AGENDA, MONTH };
ViewMode currentView = AGENDA;
unsigned long lastTouch = 0;
unsigned long lastUpdateMillis = 0;

// ------------------------- DEBUG LOG + PER-URL DEBUG -------------------------
const int LOG_LINES_MAX = 80;
std::vector<String> debugLogs; // ring buffer of recent logs

// Per-URL debug arrays (filled during fetch)
std::vector<int> lastHttpCodePerUrl;
std::vector<String> lastIcsSnippetPerUrl;
std::vector<String> lastFetchErrorPerUrl;
std::vector<String> lastUrlList; // current urls

void addDebug(const String &s) {
  char tbuf[32];
  time_t now = time(NULL);
  struct tm tmv;
  localtime_r(&now, &tmv);
  strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &tmv);
  String line = String(tbuf) + " - " + s;
  Serial.println(line);
  debugLogs.push_back(line);
  if ((int)debugLogs.size() > LOG_LINES_MAX) debugLogs.erase(debugLogs.begin());
}

// ------------------------- HELPER FUNCTIONS -------------------------
void bootSplash(const String &msg) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold12pt7b);
    display.setCursor(10, 40);
    display.println(msg);
  } while (display.nextPage());
}

void splitCalendarUrls(const String &text, std::vector<String> &out) {
  out.clear();
  int pos = 0;
  while (pos < (int)text.length()) {
    int nl = text.indexOf('\n', pos);
    if (nl < 0) nl = text.length();
    String line = text.substring(pos, nl);
    line.trim();
    if (line.length() > 5) out.push_back(line);
    pos = nl + 1;
  }
}

// ------------------------- ICS UNFOLD HELPERS -------------------------
String unfoldIcs(const String &s) {
  String r = s;
  r.replace("\r\n ", "");
  r.replace("\n ", "");
  r.replace("\r\n\t", "");
  r.replace("\n\t", "");
  return r;
}

// ------------------------- TIME & TZ -------------------------
void applyTimezone(const String &tz) {
  String posix = tz;
  if (tz == "Australia/Sydney") posix = "AEST-10AEDT,M10.1.0,M4.1.0/3";
  setenv("TZ", posix.c_str(), 1);
  tzset();
  configTzTime(posix.c_str(), "pool.ntp.org", "time.google.com");
  addDebug("Timezone applied: " + posix);
}

long timezoneOffsetSeconds() {
  time_t now = time(NULL);
  struct tm localtm = *localtime(&now);
  struct tm gmttm = *gmtime(&now);
  return (mktime(&localtm) - mktime(&gmttm));
}

// ------------------------- ICS PARSING HELPERS -------------------------
String truncateSummary(String summary, int maxLen) {
  summary.trim();
  if (summary.length() > maxLen) return summary.substring(0, maxLen - 2) + "..";
  return summary;
}

time_t parseDateTimeICS(const String &line) {
  String s = line; s.trim();
  int colon = s.lastIndexOf(':');
  if (colon < 0) return 0;
  String dt = s.substring(colon + 1);
  if (dt.length() == 8) {
    int Y = dt.substring(0,4).toInt();
    int M = dt.substring(4,6).toInt();
    int D = dt.substring(6,8).toInt();
    struct tm tmv = {0};
    tmv.tm_year = Y - 1900; tmv.tm_mon = M - 1; tmv.tm_mday = D;
    tmv.tm_hour = 0; tmv.tm_min = 0; tmv.tm_sec = 0;
    return mktime(&tmv);
  }
  if (dt.length() >= 15) {
    int Y = dt.substring(0,4).toInt();
    int M = dt.substring(4,6).toInt();
    int D = dt.substring(6,8).toInt();
    int hh = dt.substring(9,11).toInt();
    int mm = dt.substring(11,13).toInt();
    int ss = 0; if (dt.length() >= 15) ss = dt.substring(13,15).toInt();
    struct tm tmv = {0};
    tmv.tm_year = Y - 1900; tmv.tm_mon = M - 1; tmv.tm_mday = D;
    tmv.tm_hour = hh; tmv.tm_min = mm; tmv.tm_sec = ss;
    time_t t = mktime(&tmv);
    if (dt.endsWith("Z")) {
      long ofs = timezoneOffsetSeconds();
      return t + ofs;
    }
    return t;
  }
  return 0;
}

bool sameLocalDate(time_t t1, time_t t2) {
  struct tm a = *localtime(&t1);
  struct tm b = *localtime(&t2);
  return (a.tm_year==b.tm_year && a.tm_mon==b.tm_mon && a.tm_mday==b.tm_mday);
}

// ------------------------- SPIFFS per-date helpers -------------------------
// Append a single event as a JSON line into /bydate/YYYY-MM-DD.ndjson
void appendEventToDateFile(time_t dayStart, bool allDay, const String &timeStr, const String &summary, const String &sourceUrl) {
  struct tm tmv;
  localtime_r(&dayStart, &tmv);
  char dateBuf[16];
  strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &tmv);
  String path = String("/bydate/") + String(dateBuf) + ".ndjson";

  File f = SPIFFS.open(path, FILE_APPEND);
  if (!f) {
    f = SPIFFS.open(path, FILE_WRITE);
    if (!f) {
      addDebug("SPIFFS open fail for " + path);
      return;
    }
  }
  // build compact JSON line
  String json = "{";
  json += "\"date\":\"" + String(dateBuf) + "\",";
  json += String("\"allDay\":") + (allDay ? "true" : "false") + ",";
  json += "\"time\":\"" + timeStr + "\",";
  String escSummary = summary; escSummary.replace("\"", "\\\"");
  String escSrc = sourceUrl; escSrc.replace("\"","\\\"");
  json += "\"summary\":\"" + escSummary + "\",";
  json += "\"source\":\"" + escSrc + "\"";
  json += "}\n";

  f.print(json);
  f.close();
}

// Remove all /bydate files so we rebuild fresh on each refresh
void clearByDateFiles() {
  // iterate root and delete files starting with "/bydate/"
  File root = SPIFFS.open("/");
  if (!root) {
    addDebug("clearByDateFiles: cannot open SPIFFS root");
    return;
  }
  File file = root.openNextFile();
  while (file) {
    String name = String(file.name());
    if (name.startsWith("/bydate/")) {
      SPIFFS.remove(name);
      addDebug("Removed old bydate file: " + name);
    }
    file.close();
    file = root.openNextFile();
  }
}

// ------------------------- NETWORK READ HELPERS -------------------------
bool readLineTimed(WiFiClientSecure &cli, String &out, unsigned long timeoutMs=5000) {
  out = "";
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    while (cli.available()) {
      char c = cli.read();
      if (c == '\r') continue;
      if (c == '\n') return true;
      out += c;
      if (out.length() > 8192) return true; // safety cap
    }
    delay(10);
  }
  return false; // timeout
}

int readExactToBuf(WiFiClientSecure &cli, uint8_t *buf, size_t n, unsigned long timeoutMs=60000) {
  unsigned long start = millis();
  size_t got = 0;
  while (got < n && millis() - start < timeoutMs) {
    if (cli.available()) {
      int toRead = min((int)(n - got), cli.available());
      if (toRead > 0) {
        int r = cli.readBytes((char*)buf + got, toRead);
        if (r > 0) got += r;
      }
    } else {
      delay(5);
    }
  }
  return (int)got;
}

// ------------------------- DEDUPE HELPER -------------------------
bool eventExistsDuplicate(time_t s, const String &summary) {
  for (int i=0;i<eventCount;i++) {
    if (events[i].start == s && events[i].summary == summary) return true;
  }
  return false;
}



// ------------------------- STREAMING VEVENT PARSING -------------------------
bool processVEventBlockToEvents(const String &vevent, const String &sourceUrl) {
  // parse DTSTART, DTEND, SUMMARY
  String startLine = "";
  String endLine = "";
  String sumLine = "";

  int sdt = vevent.indexOf("DTSTART");
  if (sdt >= 0) {
    int eol = vevent.indexOf("\n", sdt);
    if (eol < 0) eol = vevent.length();
    startLine = vevent.substring(sdt, eol);
  }
  int edt = vevent.indexOf("DTEND");
  if (edt >= 0) {
    int eol = vevent.indexOf("\n", edt);
    if (eol < 0) eol = vevent.length();
    endLine = vevent.substring(edt, eol);
  }
  int ssum = vevent.indexOf("SUMMARY");
  if (ssum >= 0) {
    int eol = vevent.indexOf("\n", ssum);
    if (eol < 0) eol = vevent.length();
    sumLine = vevent.substring(ssum, eol);
  }

  Event ev; ev.start = 0; ev.end = 0; ev.summary = ""; ev.sourceUrl = sourceUrl;

  if (startLine.length()) ev.start = parseDateTimeICS(startLine);
  if (endLine.length()) ev.end = parseDateTimeICS(endLine);

  if (sumLine.length()) {
    int colonPos = sumLine.indexOf(':');
    if (colonPos >= 0) {
      String rawSummary = sumLine.substring(colonPos + 1);
      rawSummary.replace("\\,", ",");
      rawSummary.replace("\\;", ";");
      rawSummary.replace("\\n", "\n");
      rawSummary.replace("\\\\", "\\");
      rawSummary.trim();
      ev.summary = truncateSummary(rawSummary, SUMMARY_CHAR_LIMIT);
    }
  }

  if (ev.start == 0) return false;
  if (ev.end == 0) ev.end = ev.start;

  bool startWasAllDay = (startLine.indexOf("VALUE=DATE") >= 0) || (startLine.lastIndexOf(':') >= 0 && startLine.substring(startLine.lastIndexOf(':')+1).length() == 8);
  bool endWasAllDay   = (endLine.indexOf("VALUE=DATE") >= 0) || (endLine.lastIndexOf(':') >= 0 && endLine.substring(endLine.lastIndexOf(':')+1).length() == 8);

  bool isAllDay = (startWasAllDay || endWasAllDay);

  // make DTEND inclusive for all-day events
  if (isAllDay) {
    ev.end = ev.end + 24UL * 3600UL - 1;
  }

  const time_t oneDay = 24UL * 3600UL;
  time_t nowLocal = time(NULL);
  time_t cutoffLocal = nowLocal + (time_t)LOOKAHEAD_DAYS * oneDay;

  if (isAllDay) {
    time_t dayStart = ev.start;
    while (dayStart <= ev.end) {
      // Append to SPIFFS per-date files ALWAYS
      appendEventToDateFile(dayStart, true, "", ev.summary, sourceUrl);

      // decide whether to keep in memory
      struct tm tmDay; localtime_r(&dayStart, &tmDay);
      struct tm tmNow; localtime_r(&nowLocal, &tmNow);
      bool keep = false;
      if (tmDay.tm_year == tmNow.tm_year && tmDay.tm_mon == tmNow.tm_mon && tmDay.tm_mday == tmNow.tm_mday) keep = true;
      else if (dayStart >= nowLocal && dayStart <= cutoffLocal) keep = true;
      else if ((dayStart + oneDay - 1) > nowLocal && dayStart <= nowLocal) keep = true;

      if (keep) {
        if (!eventExistsDuplicate(dayStart, ev.summary)) {
          if (eventCount < MAX_EVENTS) {
            Event dayEv;
            dayEv.start = dayStart;
            dayEv.end = dayStart + oneDay - 1;
            dayEv.summary = ev.summary;
            dayEv.sourceUrl = sourceUrl;
            events[eventCount++] = dayEv;
          }
        }
      }
      dayStart += oneDay;
    }
  } else {
    // timed event: write to SPIFFS on start date
    struct tm st; localtime_r(&ev.start, &st);
    char timestr[16]; strftime(timestr, sizeof(timestr), "%H:%M", &st);
    appendEventToDateFile(ev.start, false, String(timestr), ev.summary, sourceUrl);

    // decide to keep in memory
    struct tm tmStart; localtime_r(&ev.start, &tmStart);
    struct tm tmNow; localtime_r(&nowLocal, &tmNow);
    bool keep = false;
    if (tmStart.tm_year == tmNow.tm_year && tmStart.tm_mon == tmNow.tm_mon && tmStart.tm_mday == tmNow.tm_mday) keep = true;
    else if (ev.start >= nowLocal && ev.start <= cutoffLocal) keep = true;
    else if (ev.end > nowLocal) keep = true;

    if (keep) {
      if (!eventExistsDuplicate(ev.start, ev.summary)) {
        if (eventCount < MAX_EVENTS) {
          ev.sourceUrl = sourceUrl;
          events[eventCount++] = ev;
        }
      }
    }
  }

  return true;
}





// call for each chunk of bytes read
void feedBytesToParser(StreamParserState &st, const uint8_t *buf, int len) {
  for (int i=0;i<len;i++) {
    char c = (char)buf[i];
    if (c == '\r') continue;
    if (c == '\n') {
      String t = st.lineBuf;
      t.trim();
      if (t == "BEGIN:VEVENT") {
        st.inEvent = true;
        st.eventBlock = "BEGIN:VEVENT\n";
        st.curEventSize = st.eventBlock.length();
      } else if (st.inEvent) {
        st.eventBlock += t;
        st.eventBlock += "\n";
        st.curEventSize += t.length() + 1;
        if (st.curEventSize > st.maxEventSize) {
          addDebug("Event block too large; skipping and resetting parser");
          st.inEvent = false;
          st.eventBlock = "";
          st.curEventSize = 0;
        } else if (t == "END:VEVENT") {
          processVEventBlockToEvents(st.eventBlock, st.sourceUrl);
          st.inEvent = false;
          st.eventBlock = "";
          st.curEventSize = 0;
        }
      } else {
        // outside VEVENT - ignore
      }
      st.lineBuf = "";
    } else {
      st.lineBuf += c;
      if (st.lineBuf.length() > 8192) {
        st.lineBuf = st.lineBuf.substring(st.lineBuf.length() - 8192);
      }
    }
  }
}

// ------------------------- MANUAL TLS STREAM FETCH + PARSE -------------------------
bool streamFetchAndParseUrl(const String &url, int urlIndex, int timeoutMs = 30000, size_t maxEventBlock = 16*1024) {
  if (urlIndex >= 0 && urlIndex < (int)lastHttpCodePerUrl.size()) {
    lastHttpCodePerUrl[urlIndex] = -1;
    lastIcsSnippetPerUrl[urlIndex] = "";
    lastFetchErrorPerUrl[urlIndex] = "";
  }

  if (!url.startsWith("https://")) {
    addDebug("URL not HTTPS: " + url);
    if (urlIndex >= 0 && urlIndex < (int)lastFetchErrorPerUrl.size()) lastFetchErrorPerUrl[urlIndex] = "not_https";
    return false;
  }

  String withoutProto = url.substring(8);
  int slashPos = withoutProto.indexOf('/');
  String hostPort = (slashPos >= 0) ? withoutProto.substring(0, slashPos) : withoutProto;
  String path = (slashPos >= 0) ? withoutProto.substring(slashPos) : "/";
  String host = hostPort;
  int port = 443;
  if (hostPort.indexOf(':') >= 0) {
    int c = hostPort.indexOf(':');
    host = hostPort.substring(0, c);
    port = hostPort.substring(c+1).toInt();
  }

  WiFiClientSecure cli;
  cli.setInsecure(); // NOTE: for production, use CA validation/pinning

  addDebug("TLS connect to " + host + ":" + String(port));
  if (!cli.connect(host.c_str(), port)) {
    addDebug("TLS connect failed");
    if (urlIndex >= 0 && urlIndex < (int)lastFetchErrorPerUrl.size()) lastFetchErrorPerUrl[urlIndex] = "tls_connect_failed";
    if (urlIndex >= 0 && urlIndex < (int)lastHttpCodePerUrl.size()) lastHttpCodePerUrl[urlIndex] = -2;
    return false;
  }

  String req = String("GET ") + path + " HTTP/1.1\r\n";
  req += "Host: " + host + "\r\n";
  req += "User-Agent: ESP32-Calendar/1.0\r\n";
  req += "Accept: text/calendar, */*\r\n";
  req += "Connection: close\r\n\r\n";
  cli.print(req);
  addDebug("Sent GET");

  String statusLine;
  if (!readLineTimed(cli, statusLine, 8000)) {
    addDebug("Timeout reading status line");
    cli.stop();
    if (urlIndex >= 0 && urlIndex < (int)lastFetchErrorPerUrl.size()) lastFetchErrorPerUrl[urlIndex] = "no_status_line";
    return false;
  }
  statusLine.trim();
  addDebug("Status: " + statusLine);
  int statusCode = -1;
  {
    int sp1 = statusLine.indexOf(' ');
    if (sp1 >= 0) {
      int sp2 = statusLine.indexOf(' ', sp1+1);
      String codeStr = (sp2 > sp1) ? statusLine.substring(sp1+1, sp2) : statusLine.substring(sp1+1);
      statusCode = codeStr.toInt();
    }
  }
  if (urlIndex >= 0 && urlIndex < (int)lastHttpCodePerUrl.size()) lastHttpCodePerUrl[urlIndex] = statusCode;

  String headerLine;
  bool isChunked = false;
  long contentLength = -1;
  String headersAll = "";
  while (true) {
    if (!readLineTimed(cli, headerLine, 3000)) {
      addDebug("Timeout reading headers");
      break;
    }
    headerLine.trim();
    if (headerLine.length() == 0) break;
    headersAll += headerLine + "\n";
    String lower = headerLine; lower.toLowerCase();
    if (lower.indexOf("transfer-encoding:") >= 0 && lower.indexOf("chunked") >= 0) isChunked = true;
    if (lower.indexOf("content-length:") >= 0) {
      int colon = headerLine.indexOf(':');
      if (colon >= 0) contentLength = headerLine.substring(colon+1).toInt();
    }
  }
  addDebug("Headers parsed; chunked=" + String(isChunked ? "yes" : "no") + " len=" + String(contentLength));

  StreamParserState parser(maxEventBlock);
  parser.sourceUrl = url;
  const int SNIPPET_CAP = 2048;
  int captured = 0;
  bool readOk = true;

  if (isChunked) {
    while (true) {
      String chunkSizeLine;
      if (!readLineTimed(cli, chunkSizeLine, 8000)) { addDebug("Timeout reading chunk size"); readOk=false; break; }
      chunkSizeLine.trim();
      int semi = chunkSizeLine.indexOf(';');
      String hexSize = (semi >= 0) ? chunkSizeLine.substring(0, semi) : chunkSizeLine;
      long chunkSize = strtol(hexSize.c_str(), NULL, 16);
      if (chunkSize <= 0) {
        String trailer;
        while (readLineTimed(cli, trailer, 500) && trailer.length() > 0) { /* skip */ }
        break;
      }
      const int READ_CHUNK = 1024;
      long remaining = chunkSize;
      while (remaining > 0) {
        int toRead = (int)min<long>(READ_CHUNK, remaining);
        std::unique_ptr<uint8_t[]> tmp(new uint8_t[toRead]);
        int got = readExactToBuf(cli, tmp.get(), toRead, 10000);
        if (got != toRead) { addDebug("Chunk data read failed"); readOk=false; break; }
        feedBytesToParser(parser, tmp.get(), got);
        if (captured < SNIPPET_CAP) {
          int capAdd = min(got, SNIPPET_CAP - captured);
          lastIcsSnippetPerUrl[urlIndex] += String((const char*)tmp.get(), capAdd);
          captured += capAdd;
        }
        remaining -= got;
      }
      if (!readOk) break;
      String dummy;
      readLineTimed(cli, dummy, 2000);
    }
  } else if (contentLength >= 0) {
    long remaining = contentLength;
    const int READ_CHUNK = 1024;
    while (remaining > 0) {
      int toRead = (int)min<long>(READ_CHUNK, remaining);
      std::unique_ptr<uint8_t[]> tmp(new uint8_t[toRead]);
      int got = readExactToBuf(cli, tmp.get(), toRead, 10000);
      if (got <= 0) { addDebug("Content-length read failed"); readOk=false; break; }
      feedBytesToParser(parser, tmp.get(), got);
      if (captured < SNIPPET_CAP) {
        int capAdd = min(got, SNIPPET_CAP - captured);
        lastIcsSnippetPerUrl[urlIndex] += String((const char*)tmp.get(), capAdd);
        captured += capAdd;
      }
      remaining -= got;
    }
  } else {
    const int READ_CHUNK = 1024;
    std::unique_ptr<uint8_t[]> tmp(new uint8_t[READ_CHUNK]);
    unsigned long start = millis();
    while (millis() - start < (unsigned long)timeoutMs) {
      if (cli.available()) {
        int r = cli.readBytes((char*)tmp.get(), READ_CHUNK);
        if (r > 0) {
          feedBytesToParser(parser, tmp.get(), r);
          if (captured < SNIPPET_CAP) {
            int capAdd = min(r, SNIPPET_CAP - captured);
            lastIcsSnippetPerUrl[urlIndex] += String((const char*)tmp.get(), capAdd);
            captured += capAdd;
          }
          start = millis();
        }
      } else {
        if (!cli.connected()) break;
        delay(10);
      }
    }
  }

  cli.stop();

  if (!readOk) {
    addDebug("Stream read failed for url index " + String(urlIndex));
    if (urlIndex >= 0 && urlIndex < (int)lastFetchErrorPerUrl.size()) lastFetchErrorPerUrl[urlIndex] = "stream_read_failed";
    return false;
  }

  if (urlIndex >= 0 && urlIndex < (int)lastIcsSnippetPerUrl.size()) {
    if (lastIcsSnippetPerUrl[urlIndex].length() == 0) lastIcsSnippetPerUrl[urlIndex] = "(no snippet captured)";
  }
  if (urlIndex >= 0 && urlIndex < (int)lastHttpCodePerUrl.size()) lastHttpCodePerUrl[urlIndex] = (statusCode <= 0) ? lastHttpCodePerUrl[urlIndex] : statusCode;
  addDebug("Stream parse complete for url index " + String(urlIndex));
  return true;
}

// ------------------------- FETCH EVENTS (uses streamFetchAndParseUrl) -------------------------
void freeEventsArray() {
  if (events) {
    delete[] events;
    events = nullptr;
    eventCount = 0;
  }
}

bool fetchEventsFromCalendarsWithDebug() {
  // Clear per-date files and in-memory structures before parse
  clearByDateFiles();

  freeEventsArray();
  if (MAX_EVENTS <= 0) MAX_EVENTS = DEFAULT_MAX_EVENTS;
  events = new Event[MAX_EVENTS];
  eventCount = 0;

  std::vector<String> urls;
  splitCalendarUrls(calendarUrlsText, urls);
  lastUrlList.clear();
  lastHttpCodePerUrl.clear();
  lastIcsSnippetPerUrl.clear();
  lastFetchErrorPerUrl.clear();
  for (size_t i=0;i<urls.size();i++) {
    lastUrlList.push_back(urls[i]);
    lastHttpCodePerUrl.push_back(-1);
    lastIcsSnippetPerUrl.push_back("");
    lastFetchErrorPerUrl.push_back("");
  }

  if (urls.size() == 0) {
    addDebug("No calendar URLs configured.");
    lastFetchOk = false;
    return false;
  }

  bool anySuccess = false;
  for (size_t u=0; u<urls.size(); u++) {
    String url = urls[u];
    addDebug("Streaming parse for URL " + String(u) + ": " + url);
    bool ok = streamFetchAndParseUrl(url, (int)u, 30000, 16*1024);
    if (!ok) addDebug("Streaming parse failed for url " + String(u));
    else anySuccess = true;
  }

  if (eventCount > 1) {
    std::sort(events, events + eventCount, [](const Event &a, const Event &b){
      if (a.start != b.start) return a.start < b.start;
      return a.summary < b.summary;
    });
  }

  lastRefreshTime = time(NULL);
  if (eventCount==0) addDebug("No events found after parsing.");
  addDebug("Fetch complete. Events found: " + String(eventCount));
  lastFetchOk = (eventCount > 0);
  return anySuccess;
}

// ------------------------- DRAWING -------------------------
String timeToHeaderString(time_t t) {
  char buf[64];
  struct tm tmv;
  localtime_r(&t, &tmv);
  strftime(buf, sizeof(buf), "%d %b - %I:%M %p", &tmv);
  return String(buf);
}

void drawStatusIcons(bool wifiConnected, bool apMode, bool fetchOk) {
  int sx = display.width() - 100;  // right-side block (adjust as needed)
  int sy = 10;                     // top Y for first line

  display.setFont(&FreeMonoBold9pt7b);

  // First line: WiFi / AP
  display.setCursor(sx, sy);
  if (wifiConnected) display.print("WiFi:OK");
  else if (apMode) display.print("AP Mode");
  else display.print("WiFi:ERR");

  // Second line: Update status
  sy += 14;  // move down for next line (font height ~12–14px)
  display.setCursor(sx, sy);
  if (fetchOk && lastRefreshTime != 0) {
    struct tm tmv;
    localtime_r(&lastRefreshTime, &tmv);
    char tbuf[16];
    strftime(tbuf, sizeof(tbuf), "%H:%M", &tmv);
    display.print("Upd:" + String(tbuf));
  } else {
    display.print("NoUpd");
  }
}

void drawHeader(const String &viewName, bool wifiConnected, bool apMode) {
  display.setFont(&FreeSansBold12pt7b);
  display.setTextColor(GxEPD_BLACK);
  display.setCursor(2, 18);
  //Main Header name
  display.print(viewName);
  time_t now = time(NULL);
  char dateBuf[32]; struct tm tmv;
  localtime_r(&now, &tmv);
  strftime(dateBuf, sizeof(dateBuf), "%d %b", &tmv);
  //Main header date
  display.print(dateBuf);
  String lastRef = (lastRefreshTime==0) ? "Never" : timeToHeaderString(lastRefreshTime);
  display.setCursor(150, 10);
  display.setFont(&FreeMonoBold9pt7b);
  // status icons
  drawStatusIcons(wifiConnected, apMode, lastFetchOk);
}

int daysInMonthCalc(int year, int month0based) {
  int month = month0based + 1;
  if (month == 2) { bool leap = ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0)); return leap ? 29 : 28; }
  int mdays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  return mdays[month-1];
}

void drawAgendaView(bool wifiConnected, bool apMode) {
  drawHeader("AGENDA - ", wifiConnected, apMode);
  display.setTextColor(GxEPD_BLACK);
  display.setFont(&FreeMonoBold9pt7b);

  int y = 55;
  const int maxRows = 12;
  int shown = 0;
  const int timeX = 2;
  const int summaryX = 140;
  const int lineHeight = 20;

  for (int i = 0; i < eventCount && shown < maxRows; i++) {
    struct tm evtm; localtime_r(&events[i].start, &evtm);
    char buf[40];

    // All-day
    if (evtm.tm_hour == 0 && evtm.tm_min == 0) {
      strftime(buf, sizeof(buf), "%d %b", &evtm);
      display.setCursor(timeX, y);
      display.print(buf);
      display.setCursor(timeX + 70, y);
      display.print("(DAY)");
      display.setCursor(summaryX, y);
      display.print(events[i].summary);
    } else {
      strftime(buf, sizeof(buf), "%d %b %H:%M", &evtm);
      display.setCursor(timeX, y);
      display.print(buf);
      display.setCursor(summaryX, y);
      display.print(events[i].summary);
    }

    y += lineHeight;
    shown++;
    if (y > display.height() - 20) break;
  }

  if (shown == 0) {
    display.setCursor(5, 55);
    display.print("No events today");
  }
}

void drawMonthView(bool wifiConnected, bool apMode) {
  drawHeader("MONTH - ", wifiConnected, apMode);

  struct tm today;
  if (!getLocalTime(&today)) return;

  int year = today.tm_year + 1900;
  int month = today.tm_mon;

  const char* days[] = {"Su","Mo","Tu","We","Th","Fr","Sa"};
  display.setFont(&FreeMonoBold9pt7b);

  int startX = 5;
  int startY = 56;
  int cellW = 55;
  int cellH = 28;

  for (int d = 0; d < 7; d++) {
    display.setCursor(startX + d*cellW, startY - 15);
    display.print(days[d]);
  }

  struct tm firstTm = {};
  firstTm.tm_year = year - 1900;
  firstTm.tm_mon  = month;
  firstTm.tm_mday = 1;
  mktime(&firstTm);
  int startWeekday = firstTm.tm_wday;

  int daysThisMonth = daysInMonthCalc(year, month);
  int day = 1;

  for (int row = 0; row < 6; row++) {
    for (int col = 0; col < 7; col++) {
      int x = startX + col*cellW;
      int y = startY + row*cellH;
      if (row == 0 && col < startWeekday) continue;
      if (day > daysThisMonth) continue;

      display.setCursor(x, y);
      display.print(day);

      if (day == today.tm_mday) {
        display.drawRect(x - 2, y - 12, cellW - 6, cellH - 6, GxEPD_BLACK);
      }

      int dots = 0;
      for (int i = 0; i < eventCount; i++) {
        struct tm evtm; localtime_r(&events[i].start, &evtm);
        if (evtm.tm_year + 1900 == year && evtm.tm_mon == month && evtm.tm_mday == day) {
          if (dots < 3) display.fillCircle(x + 23 + dots*6, y-5 + 10, 3, GxEPD_BLACK);
          dots++;
        }
      }

      day++;
    }
  }

  int totalCells = startWeekday + daysThisMonth;
  int rowsUsed = (totalCells + 6) / 7;
  int summaryY = startY + rowsUsed*cellH + 28;
  if (summaryY > display.height() - 40) summaryY = display.height() - 40;

  display.drawLine(5, summaryY - 18, display.width() - 5, summaryY - 15, GxEPD_BLACK);

  display.setFont(&FreeSansBold12pt7b);
  char dateLabel[40];
  strftime(dateLabel, sizeof(dateLabel), "Today %d %b:", &today);
  display.setCursor(5, summaryY + 2);
  display.print(dateLabel);

  int lineY = summaryY + 22;
  bool foundEvent = false;
  display.setFont(&FreeMonoBold9pt7b);
  for (int i = 0; i < eventCount; i++) {
    struct tm evtm; localtime_r(&events[i].start, &evtm);
    if (evtm.tm_year == today.tm_year && evtm.tm_mon == today.tm_mon && evtm.tm_mday == today.tm_mday) {
      foundEvent = true;
      display.setCursor(10, lineY);
      display.print(events[i].summary);
      lineY += 16;
      if (lineY > display.height() - 10) break;
    }
  }
  if (!foundEvent) {
    display.setCursor(10, lineY);
    display.print("No events today");
  }
}

void renderDisplay(bool wifiConnected, bool apMode) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    if (currentView == AGENDA) drawAgendaView(wifiConnected, apMode);
    else drawMonthView(wifiConnected, apMode);
  } while (display.nextPage());
}

// ------------------------- WEB UI with Debug -------------------------
String htmlEscape(const String &s) {
  String r;
  for (char c: s) {
    if (c == '&') r += "&amp;";
    else if (c == '<') r += "&lt;";
    else if (c == '>') r += "&gt;";
    else r += c;
  }
  return r;
}

String buildRootPage(bool apMode) {
  // events table
  String eventsTable = "<table border='1' cellpadding='6' style='border-collapse:collapse;width:100%'>";
  eventsTable += "<tr style='background:#eee'><th>Date</th><th>Time</th><th>Title</th><th>Source</th></tr>";
  for (int i=0;i<eventCount;i++) {
    struct tm evtm; localtime_r(&events[i].start, &evtm);
    char datebuf[32], timebuf[32];
    strftime(datebuf, sizeof(datebuf), "%Y-%m-%d", &evtm);
    if (evtm.tm_hour==0 && evtm.tm_min==0) strcpy(timebuf, "All day");
    else strftime(timebuf, sizeof(timebuf), "%H:%M", &evtm);
    eventsTable += "<tr><td>" + String(datebuf) + "</td><td>" + String(timebuf) + "</td><td>" + htmlEscape(events[i].summary) + "</td><td>" + htmlEscape(events[i].sourceUrl) + "</td></tr>";
  }
  eventsTable += "</table>";

  // per-url debug
  String urlDebug = "<h3>Per-URL debug</h3><table border='1' cellpadding='6' style='border-collapse:collapse;width:100%'><tr style='background:#eee'><th>URL</th><th>HTTP</th><th>Error</th><th>ICS Snippet (first 2k chars)</th></tr>";
  for (size_t i=0;i<lastUrlList.size();i++) {
    String url = htmlEscape(lastUrlList[i]);
    String code = (i < lastHttpCodePerUrl.size()) ? String(lastHttpCodePerUrl[i]) : "N/A";
    String err = (i < lastFetchErrorPerUrl.size()) ? htmlEscape(lastFetchErrorPerUrl[i]) : "";
    String snippet = (i < lastIcsSnippetPerUrl.size()) ? htmlEscape(lastIcsSnippetPerUrl[i]) : "";
    if (snippet.length() == 0) snippet = "(empty)";
    urlDebug += "<tr><td style='max-width:240px;overflow:auto;'>" + url + "</td><td>" + code + "</td><td>" + err + "</td><td><pre style='max-height:200px;overflow:auto;'>" + snippet + "</pre></td></tr>";
  }
  urlDebug += "</table>";

  // recent logs
  String logsHtml = "<h3>Recent logs</h3><pre style='max-height:300px;overflow:auto;background:#111;color:#eee;padding:8px;'>";
  for (const auto &ln : debugLogs) logsHtml += htmlEscape(ln) + "\n";
  logsHtml += "</pre>";

  // status block
  String status = "<h3>Device status</h3><ul>";
  status += "<li>WiFi mode: " + String((WiFi.getMode()==WIFI_AP) ? "AP" : "STA") + "</li>";
  status += "<li>WiFi connected: " + String(WiFi.status()==WL_CONNECTED ? "yes" : "no") + "</li>";
  status += "<li>mDNS: " + String(MDNS.queryHost("calendarstation") ? "resolved" : "unknown") + "</li>";
  char tbuf[64];
  struct tm curt;
  if (getLocalTime(&curt)) { strftime(tbuf, sizeof(tbuf), "%c", &curt); status += "<li>Local time: " + String(tbuf) + "</li>"; }
  else status += "<li>Local time: (not synced)</li>";
  status += "<li>Last refresh time: " + String((lastRefreshTime==0) ? "Never" : timeToHeaderString(lastRefreshTime)) + "</li>";
  status += "<li>Events parsed: " + String(eventCount) + "</li>";
  status += "</ul>";

  // page
  String html = "<!doctype html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>"
                "<title>Calendar Station - Debug</title>"
                "<style>body{font-family:Arial;padding:8px} label{display:block;font-weight:600;margin-top:8px} input,textarea,select{width:100%;padding:8px;margin:6px 0} button{background:#007bff;color:#fff;padding:8px;border:none;border-radius:4px} table{width:100%;font-size:13px;border-collapse:collapse} th,td{padding:6px;border:1px solid #ddd}</style></head><body>";
  html += "<h1>Calendar Station</h1>";
  if (apMode) html += "<p style='color:green'>AP mode: connect to <strong>" + String(AP_SSID) + "</strong> password <strong>" + String(AP_PASS) + "</strong></p>";
  html += "<form method='POST' action='/save'>";
  html += "<label>WiFi SSID</label><input name='ssid' value='" + wifi_ssid + "'>";
  html += "<label>WiFi Password</label><input name='pass' value='" + wifi_pass + "'>";
  html += "<label>Timezone</label><input name='tz' value='" + TZ_STRING + "'>";
  html += "<label>Refresh minutes</label><input name='refresh' value='" + String(REFRESH_INTERVAL_MIN) + "'>";
  html += "<label>Lookahead days</label><input name='lookahead' value='" + String(LOOKAHEAD_DAYS) + "'>";
  html += "<label>Summary char limit</label><input name='summarylimit' value='" + String(SUMMARY_CHAR_LIMIT) + "'>";
  html += "<label>Calendar URLs (one per line)</label><textarea name='calurls' rows='6'>" + calendarUrlsText + "</textarea>";
  // Buttons: Save, Refresh (waits for response), Update -> OTA page
  html += "<button type='submit'>Save</button> ";
  html += "<button type='button' onclick='(async ()=>{ try { let r = await fetch(\"/refresh\"); let txt = await r.text(); if (r.ok && txt.trim()===\"OK\") { location.reload(); } else { alert(\"Refresh failed: \" + txt); } } catch(e) { alert(\"Refresh error: \" + e.message); } })()'>Refresh now</button> ";
  html += "<button type='button' onclick='location.href=\"/update\"'>Update (OTA)</button>";
  html += "</form><hr>";
  html += status;
  html += "<hr>" + urlDebug;
  html += "<hr>" + eventsTable;
  html += "<hr>" + logsHtml;
  html += "</body></html>";
  return html;
}

void setupWebServer() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    bool apMode = (WiFi.getMode() == WIFI_AP);
    request->send(200, "text/html", buildRootPage(apMode));
  });

  server.on("/refresh", HTTP_GET, [](AsyncWebServerRequest *request){
    addDebug("Manual refresh requested via web UI");
    bool ok = fetchEventsFromCalendarsWithDebug();
    request->send(200, "text/plain", ok ? "OK" : "FAIL");
  });

  server.on("/save", HTTP_POST, [](AsyncWebServerRequest *request){
    if (request->hasParam("ssid", true)) wifi_ssid = request->getParam("ssid", true)->value();
    if (request->hasParam("pass", true)) wifi_pass = request->getParam("pass", true)->value();
    if (request->hasParam("tz", true)) TZ_STRING = request->getParam("tz", true)->value();
    if (request->hasParam("refresh", true)) REFRESH_INTERVAL_MIN = request->getParam("refresh", true)->value().toInt();
    if (request->hasParam("lookahead", true)) LOOKAHEAD_DAYS = request->getParam("lookahead", true)->value().toInt();
    if (request->hasParam("summarylimit", true)) SUMMARY_CHAR_LIMIT = request->getParam("summarylimit", true)->value().toInt();
    if (request->hasParam("calurls", true)) calendarUrlsText = request->getParam("calurls", true)->value();

    // persist
    preferences.putString("ssid", wifi_ssid);
    preferences.putString("pass", wifi_pass);
    preferences.putString("tz", TZ_STRING);
    preferences.putInt("refresh", REFRESH_INTERVAL_MIN);
    preferences.putInt("lookahead", LOOKAHEAD_DAYS);
    preferences.putInt("summarylimit", SUMMARY_CHAR_LIMIT);
    preferences.putInt("maxevents", MAX_EVENTS);
    preferences.putString("calurls", calendarUrlsText);

    addDebug("Settings saved via web UI");
    request->send(200, "text/html", "<p>Settings saved. Return to <a href='/'>Home</a>.</p>");
  });

  server.on("/scan", HTTP_GET, [](AsyncWebServerRequest *request){
    int n = WiFi.scanNetworks();
    String options = "";
    for (int i=0;i<n;i++) {
      String ss = WiFi.SSID(i);
      options += "<option value='" + ss + "'>" + ss + " (" + String(WiFi.RSSI(i)) + "dBm)</option>";
    }
    if (n==0) options = "<option value=''>No networks</option>";
    request->send(200, "text/plain", options);
  });

  server.on("/reboot", HTTP_POST, [](AsyncWebServerRequest *request){
    addDebug("Reboot requested via web UI");
    request->send(200, "text/html", "<p>Rebooting...</p>");
    delay(300);
    ESP.restart();
  });

  // endpoint to list bydate files
  server.on("/bydate", HTTP_GET, [](AsyncWebServerRequest *request){
    String html = "<h1>/bydate files</h1><ul>";
    File root = SPIFFS.open("/");
    if (root) {
      File f = root.openNextFile();
      while (f) {
        String fn = String(f.name());
        if (fn.startsWith("/bydate/")) html += "<li><a href='" + fn + "'>" + fn + "</a></li>";
        f.close();
        f = root.openNextFile();
      }
    } else html += "<li>SPIFFS root open failed</li>";
    html += "</ul>";
    request->send(200, "text/html", html);
  });

  server.begin();
  ElegantOTA.begin(&server);
  addDebug("Web server started");
}

// ------------------------- WiFi/AP helpers -------------------------
void startAPMode() {
  WiFi.mode(WIFI_AP);
  bool ok = WiFi.softAP(AP_SSID, AP_PASS);
  if (ok) {
    addDebug("AP started: " + String(AP_SSID));
    bootSplash("AP Mode\nConnect to\n" + String(AP_SSID) + "\nPassword: " + String(AP_PASS));
  } else {
    addDebug("Failed to start AP");
    bootSplash("AP Failed\nCheck device");
  }
}

bool connectWiFiWithRetries(int retries=8) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
  addDebug("Connecting to WiFi: " + wifi_ssid);
  int attempt = 0;
  while (WiFi.status() != WL_CONNECTED && attempt < retries) {
    delay(1000);
    attempt++;
  }
  if (WiFi.status()==WL_CONNECTED) {
    addDebug("WiFi connected, IP: " + WiFi.localIP().toString());
    return true;
  } else {
    addDebug("WiFi connection failed after " + String(retries) + " attempts");
    return false;
  }
}

// ------------------------- SETTINGS / BOOT -------------------------
void loadSettings() {
  wifi_ssid = preferences.getString("ssid", DEFAULT_WIFI_SSID);
  wifi_pass = preferences.getString("pass", DEFAULT_WIFI_PASS);
  calendarUrlsText = preferences.getString("calurls", DEFAULT_CAL_URLS);
  REFRESH_INTERVAL_MIN = preferences.getInt("refresh", DEFAULT_REFRESH_MIN);
  LOOKAHEAD_DAYS = preferences.getInt("lookahead", DEFAULT_LOOKAHEAD_DAYS);
  SUMMARY_CHAR_LIMIT = preferences.getInt("summarylimit", DEFAULT_SUMMARY_CHAR_LIMIT);
  MAX_EVENTS = preferences.getInt("maxevents", DEFAULT_MAX_EVENTS);
  TZ_STRING = preferences.getString("tz", DEFAULT_TIMEZONE);
  addDebug("Settings loaded");
}

void setup() {
  Serial.begin(115200);
  delay(10);

  if (!SPIFFS.begin(true)) {
    Serial.println("SPIFFS mount failed!");
  } else addDebug("SPIFFS mounted");

  preferences.begin("calcfg", false);

  display.init(115200, true, 50, false);
  display.setRotation(4);
  display.setFullWindow();

  bootSplash("Google Calendar loading...");

  pinMode(TOUCH_PIN, INPUT_PULLUP);

  loadSettings();

  bool wifiOk = connectWiFiWithRetries(8);
  if (!wifiOk) {
    addDebug("WiFi failed at startup, entering AP fallback");
    startAPMode();
  } else {
    applyTimezone(TZ_STRING);
    struct tm ti;
    if (getLocalTime(&ti)) {
      char buf[64]; strftime(buf, sizeof(buf), "%c", &ti);
      addDebug("Time synced: " + String(buf));
    } else addDebug("Time sync failed at startup");
    if (MDNS.begin("calendarstation")) addDebug("mDNS started");
    else addDebug("mDNS failed");
  }

  setupWebServer();

  int n = WiFi.scanNetworks();
  addDebug("Network scan: found " + String(n) + " networks");

  // initial fetch
  bool ok = false;
  for (int attempt=0; attempt<4 && !ok; attempt++) {
    ok = fetchEventsFromCalendarsWithDebug();
    if (!ok) {
      addDebug("Calendar fetch attempt " + String(attempt+1) + " failed");
      delay(2000);
    }
  }

  bool apMode = (WiFi.getMode() == WIFI_AP);
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  renderDisplay(wifiConnected, apMode);
  lastUpdateMillis = millis();
}

// ------------------------- main loop -------------------------
void loop() {
  // touch handling
  if (millis() - lastTouch > 500) {
    int state = digitalRead(TOUCH_PIN);
    if (state == LOW) {
      delay(30);
      if (digitalRead(TOUCH_PIN) == LOW) {
        lastTouch = millis();
        currentView = (currentView == AGENDA) ? MONTH : AGENDA;
        bool apMode = (WiFi.getMode() == WIFI_AP);
        bool wifiConnected = (WiFi.status() == WL_CONNECTED);
        renderDisplay(wifiConnected, apMode);
        addDebug("View toggled to " + String(currentView==AGENDA ? "AGENDA " : "MONTH"));
        while (digitalRead(TOUCH_PIN) == LOW) delay(20);
        delay(50);
      }
    }
  }

  static unsigned long lastWifiReconnectAttempt = 0;
  if (wifiReconnectRequested) {
    if (millis() - lastWifiReconnectAttempt > 5000) {
      lastWifiReconnectAttempt = millis();
      wifiReconnectRequested = false;
      addDebug("Performing WiFi reconnect (requested by fetch)");
      WiFi.disconnect(true);
      delay(500);
      WiFi.reconnect();
      unsigned long t0 = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(200);
      if (WiFi.status() == WL_CONNECTED) {
        addDebug("WiFi reconnected, IP: " + WiFi.localIP().toString());
        fetchEventsFromCalendarsWithDebug();
        bool apMode = (WiFi.getMode() == WIFI_AP);
        renderDisplay(true, apMode);
      } else {
        addDebug("WiFi reconnect attempt failed");
      }
    }
  }

  if (millis() - lastUpdateMillis > (unsigned long)REFRESH_INTERVAL_MIN * 60000UL) {
    lastUpdateMillis = millis();
    addDebug("Periodic refresh triggered");
    bool ok = fetchEventsFromCalendarsWithDebug();
    if (!ok) addDebug("Periodic fetch failed");
    bool apMode = (WiFi.getMode() == WIFI_AP);
    bool wifiConnected = (WiFi.status() == WL_CONNECTED);
    renderDisplay(wifiConnected, apMode);
  }

  // AP mode prefs check
  if (WiFi.getMode() == WIFI_AP) {
    static unsigned long lastPrefCheck = 0;
    if (millis() - lastPrefCheck > 5000) {
      lastPrefCheck = millis();
      String newSsid = preferences.getString("ssid", DEFAULT_WIFI_SSID);
      String newPass = preferences.getString("pass", DEFAULT_WIFI_PASS);
      if (newSsid != wifi_ssid || newPass != wifi_pass) {
        wifi_ssid = newSsid; wifi_pass = newPass;
        addDebug("Prefs changed, trying station connect...");
        WiFi.softAPdisconnect(true);
        bool ok = connectWiFiWithRetries(8);
        if (ok) {
          applyTimezone(TZ_STRING);
          if (MDNS.begin("calendarstation")) addDebug("mDNS started after AP");
          renderDisplay(true, false);
        } else startAPMode();
      }
    }
  }

  delay(100);
}
