// ============================================================================
//  WebDAV server - network drive access to USB / eMMC / internal flash
//  Methods: OPTIONS PROPFIND PROPPATCH GET HEAD PUT DELETE MKCOL MOVE COPY
//           LOCK UNLOCK  (locks are advisory/fake - enough for Windows/macOS)
// ============================================================================
#include "webdav.h"
#include "config.h"
#include "event_log.h"
#include "storage.h"

#include <WiFi.h>
#include <Preferences.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <time.h>
#include "esp_heap_caps.h"

namespace WebDav {

static const int MAX_WORKERS = 4;
static const size_t IOBUF = 8192;

static volatile bool s_en = true;
static volatile int s_workers = 0;
static volatile uint32_t s_reqs = 0;
static volatile uint64_t s_rx = 0, s_tx = 0;
static volatile uint32_t s_lastReq = 0;
static char s_lastClient[20] = "";
static char s_lastLine[96] = "";

// ---------------------------------------------------------------- connection
struct Conn {
  WiFiClient c;
  uint8_t rb[1024];
  int rpos = 0, rlen = 0;
  uint8_t *buf = nullptr;  // IOBUF, DMA capable
  // request
  String method, url, path;
  int64_t clen = -1;
  bool chunked = false, keep = true, expect100 = false;
  String depth, dest, overwrite, range, lockToken;
  // chunked response
  String out;
};

static bool fill(Conn &k, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (true) {
    int a = k.c.available();
    if (a > 0) {
      int n = k.c.read(k.rb, a > (int)sizeof(k.rb) ? sizeof(k.rb) : a);
      if (n > 0) {
        k.rpos = 0;
        k.rlen = n;
        s_rx += n;
        return true;
      }
    }
    if (!k.c.connected()) return false;
    if (millis() - t0 > timeoutMs) return false;
    delay(2);
  }
}

static int getc_(Conn &k, uint32_t to) {
  if (k.rpos >= k.rlen && !fill(k, to)) return -1;
  return k.rb[k.rpos++];
}

static bool readLine(Conn &k, String &l, uint32_t to = 15000) {
  l = "";
  while (true) {
    int ch = getc_(k, to);
    if (ch < 0) return false;
    if (ch == '\n') break;
    if (ch != '\r' && l.length() < 2048) l += (char)ch;
  }
  return true;
}

// read up to n body bytes (from the line buffer first, then the socket)
static int readRaw(Conn &k, uint8_t *dst, int n, uint32_t to = 15000) {
  if (k.rpos < k.rlen) {
    int m = min(n, k.rlen - k.rpos);
    memcpy(dst, k.rb + k.rpos, m);
    k.rpos += m;
    return m;
  }
  uint32_t t0 = millis();
  while (true) {
    int a = k.c.available();
    if (a > 0) {
      int r = k.c.read(dst, min(n, a));
      if (r > 0) {
        s_rx += r;
        return r;
      }
    }
    if (!k.c.connected() || millis() - t0 > to) return -1;
    delay(1);
  }
}

// streams the request body to a callback; handles Content-Length and chunked
template <typename F>
static bool readBody(Conn &k, F sink) {
  if (k.chunked) {
    String l;
    while (true) {
      if (!readLine(k, l)) return false;
      long sz = strtol(l.c_str(), nullptr, 16);
      if (sz <= 0) {
        do {  // trailers
          if (!readLine(k, l)) return false;
        } while (l.length());
        return true;
      }
      while (sz > 0) {
        int r = readRaw(k, k.buf, min((long)IOBUF, sz));
        if (r <= 0) return false;
        if (!sink(k.buf, r)) return false;
        sz -= r;
      }
      if (!readLine(k, l)) return false;  // CRLF after chunk
    }
  }
  int64_t left = k.clen > 0 ? k.clen : 0;
  while (left > 0) {
    int r = readRaw(k, k.buf, (int)min((int64_t)IOBUF, left));
    if (r <= 0) return false;
    if (!sink(k.buf, r)) return false;
    left -= r;
  }
  return true;
}

static bool discardBody(Conn &k) {
  return readBody(k, [](uint8_t *, int) { return true; });
}

static String bodyString(Conn &k, size_t maxLen = 16384) {
  String s;
  readBody(k, [&](uint8_t *d, int n) {
    if (s.length() + n <= maxLen) s.concat((const char *)d, n);
    return true;
  });
  return s;
}

static bool sendAll(Conn &k, const uint8_t *d, size_t n) {
  while (n) {
    size_t w = k.c.write(d, n);
    if (w == 0) return false;
    s_tx += w;
    d += w;
    n -= w;
  }
  return true;
}
static bool sendStr(Conn &k, const String &s) { return sendAll(k, (const uint8_t *)s.c_str(), s.length()); }

static const char *reason(int code) {
  switch (code) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 207: return "Multi-Status";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 412: return "Precondition Failed";
    case 415: return "Unsupported Media Type";
    case 416: return "Range Not Satisfiable";
    case 423: return "Locked";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 507: return "Insufficient Storage";
    default: return "";
  }
}

static String head(Conn &k, int code, const char *extra = "") {
  String h = "HTTP/1.1 ";
  h += code;
  h += ' ';
  h += reason(code);
  h += "\r\nServer: ESP32-S3-Storage\r\nDAV: 1, 2\r\nMS-Author-Via: DAV\r\nAccess-Control-Allow-Origin: *\r\n";
  h += k.keep ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
  h += extra;
  return h;
}

// complete response with a small body
static void reply(Conn &k, int code, const String &body = "", const char *type = "text/plain; charset=utf-8",
                  const char *extra = "") {
  String h = head(k, code, extra);
  if (code != 204 && code != 304) {
    h += "Content-Type: ";
    h += type;
    h += "\r\nContent-Length: ";
    h += body.length();
    h += "\r\n";
  }
  h += "\r\n";
  sendStr(k, h);
  if (body.length() && k.method != "HEAD") sendStr(k, body);
}

// ---- chunked streaming (PROPFIND / directory listing) ----
static void chunkFlush(Conn &k) {
  if (!k.out.length()) return;
  char hx[12];
  snprintf(hx, sizeof(hx), "%X\r\n", k.out.length());
  sendAll(k, (const uint8_t *)hx, strlen(hx));
  k.out += "\r\n";
  sendStr(k, k.out);
  k.out = "";
}
static void chunk(Conn &k, const String &s) {
  k.out += s;
  if (k.out.length() > 2800) chunkFlush(k);
}
static void chunkEnd(Conn &k) {
  chunkFlush(k);
  sendAll(k, (const uint8_t *)"0\r\n\r\n", 5);
}

// ---------------------------------------------------------------- helpers
static String urlDecode(const String &s) {
  String o;
  o.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    char ch = s[i];
    if (ch == '%' && i + 2 < s.length()) {
      char h[3] = {s[i + 1], s[i + 2], 0};
      o += (char)strtol(h, nullptr, 16);
      i += 2;
    } else {
      o += ch;
    }
  }
  return o;
}

static String urlEncode(const String &s) {
  static const char *hx = "0123456789ABCDEF";
  String o;
  o.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t ch = s[i];
    if (isalnum(ch) || ch == '/' || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      o += (char)ch;
    } else {
      o += '%';
      o += hx[ch >> 4];
      o += hx[ch & 15];
    }
  }
  return o;
}

static String xmlEsc(const String &s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char ch = s[i];
    if (ch == '&') o += "&amp;";
    else if (ch == '<') o += "&lt;";
    else if (ch == '>') o += "&gt;";
    else if (ch == '"') o += "&quot;";
    else o += ch;
  }
  return o;
}

static String httpDate(time_t t) {
  struct tm g;
  gmtime_r(&t, &g);
  char b[40];
  strftime(b, sizeof(b), "%a, %d %b %Y %H:%M:%S GMT", &g);
  return b;
}
static String isoDate(time_t t) {
  struct tm g;
  gmtime_r(&t, &g);
  char b[32];
  strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &g);
  return b;
}

static time_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (time_t)era * 146097 + (time_t)doe - 719468;
}

// "Mon, 08 Dec 2026 10:00:00 GMT" -> epoch (0 on error)
static time_t parseHttpDate(const String &s) {
  int d, y, H, M, S;
  char mon[4] = {0};
  const char *p = strchr(s.c_str(), ',');
  p = p ? p + 1 : s.c_str();
  if (sscanf(p, " %d %3s %d %d:%d:%d", &d, mon, &y, &H, &M, &S) != 6) return 0;
  static const char *MS = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *f = strstr(MS, mon);
  if (!f) return 0;
  int m = (f - MS) / 3 + 1;
  return daysFromCivil(y, m, d) * 86400 + H * 3600 + M * 60 + S;
}

static const char *mimeOf(const String &p) {
  String e = p.substring(p.lastIndexOf('.') + 1);
  e.toLowerCase();
  if (e == "txt" || e == "log" || e == "csv" || e == "md" || e == "ini" || e == "json") return "text/plain; charset=utf-8";
  if (e == "htm" || e == "html") return "text/html; charset=utf-8";
  if (e == "jpg" || e == "jpeg") return "image/jpeg";
  if (e == "png") return "image/png";
  if (e == "gif") return "image/gif";
  if (e == "pdf") return "application/pdf";
  if (e == "mp3") return "audio/mpeg";
  if (e == "mp4") return "video/mp4";
  if (e == "zip") return "application/zip";
  return "application/octet-stream";
}

// "/emmc/a/b.txt" -> drive EMMC, rel "/a/b.txt"; "/" -> root (drv NONE)
struct Target {
  bool root = false, valid = false;
  uint8_t drv = Storage::NONE;
  String rel, real;
};

static Target mapPath(String p) {
  Target t;
  if (p.indexOf("/../") >= 0 || p.endsWith("/..")) return t;
  while (p.length() > 1 && p.endsWith("/")) p.remove(p.length() - 1);
  if (p == "" || p == "/") {
    t.root = t.valid = true;
    return t;
  }
  int s = p.indexOf('/', 1);
  String key = s < 0 ? p.substring(1) : p.substring(1, s);
  uint8_t id;
  if (!Storage::parse(key, id) || isdigit(key[0])) return t;
  t.drv = id;
  t.rel = s < 0 ? "/" : p.substring(s);
  t.real = Storage::realPath(id, t.rel);
  t.valid = Storage::mounted(id);
  return t;
}

static String hrefOf(const Target &t) {
  if (t.root) return "/";
  String h = "/";
  h += Storage::key(t.drv);
  if (t.rel != "/") h += t.rel;
  return h;
}

// ---------------------------------------------------------------- PROPFIND
static void propEntry(Conn &k, const String &href, const String &name, bool dir, uint64_t size, time_t mt,
                      int8_t quotaDrv = -1) {
  String r = "<D:response><D:href>";
  r += xmlEsc(urlEncode(href));
  if (dir && !href.endsWith("/")) r += "/";
  r += "</D:href><D:propstat><D:prop><D:displayname>";
  r += xmlEsc(name);
  r += "</D:displayname>";
  if (mt < 100000) mt = time(nullptr);
  r += "<D:creationdate>" + isoDate(mt) + "</D:creationdate>";
  r += "<D:getlastmodified>" + httpDate(mt) + "</D:getlastmodified>";
  if (dir) {
    r += "<D:resourcetype><D:collection/></D:resourcetype>";
    if (quotaDrv >= 0) {
      uint64_t tot = 0, fr = 0;
      Storage::space(quotaDrv, tot, fr);
      r += "<D:quota-available-bytes>" + String(fr) + "</D:quota-available-bytes>";
      r += "<D:quota-used-bytes>" + String(tot - fr) + "</D:quota-used-bytes>";
    }
  } else {
    r += "<D:resourcetype/><D:getcontentlength>" + String(size) + "</D:getcontentlength>";
    r += "<D:getcontenttype>";
    r += mimeOf(name);
    r += "</D:getcontenttype><D:getetag>\"" + String((uint32_t)mt, HEX) + "-" + String((uint32_t)size, HEX) +
         "\"</D:getetag>";
  }
  r += "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype>"
       "</D:lockentry></D:supportedlock>";
  r += "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
  chunk(k, r);
}

static void doPropfind(Conn &k, const Target &t) {
  discardBody(k);
  bool deep = k.depth != "0";
  if (t.root) {
    sendStr(k, head(k, 207, "Content-Type: application/xml; charset=utf-8\r\nTransfer-Encoding: chunked\r\n\r\n"));
    chunk(k, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    propEntry(k, "/", "ESP32-S3", true, 0, 0);
    if (deep)
      for (uint8_t i = 0; i < Storage::COUNT; i++)
        if (Storage::mounted(i)) propEntry(k, String("/") + Storage::key(i) + "/", Storage::key(i), true, 0, 0, i);
    chunk(k, "</D:multistatus>");
    chunkEnd(k);
    return;
  }
  struct stat st;
  bool isRoot = t.rel == "/";
  if (!isRoot && stat(t.real.c_str(), &st) != 0) return reply(k, 404, "not found");
  bool dir = isRoot || S_ISDIR(st.st_mode);
  sendStr(k, head(k, 207, "Content-Type: application/xml; charset=utf-8\r\nTransfer-Encoding: chunked\r\n\r\n"));
  chunk(k, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
  String href = hrefOf(t);
  String name = isRoot ? String(Storage::key(t.drv)) : t.rel.substring(t.rel.lastIndexOf('/') + 1);
  propEntry(k, href, name, dir, dir ? 0 : st.st_size, isRoot ? 0 : st.st_mtime, isRoot ? t.drv : -1);
  if (dir && deep) {
    DIR *d = opendir(isRoot ? Storage::mountPoint(t.drv) : t.real.c_str());
    if (d) {
      String base = href.endsWith("/") ? href : href + "/";
      String rbase = (isRoot ? String(Storage::mountPoint(t.drv)) : t.real) + "/";
      struct dirent *e;
      while ((e = readdir(d)) != nullptr) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat cs;
        if (stat((rbase + e->d_name).c_str(), &cs) != 0) continue;
        bool cd = S_ISDIR(cs.st_mode);
        propEntry(k, base + e->d_name, e->d_name, cd, cd ? 0 : cs.st_size, cs.st_mtime);
      }
      closedir(d);
    }
  }
  chunk(k, "</D:multistatus>");
  chunkEnd(k);
}

// Windows sets Win32 times/attributes after a copy - apply mtime, accept the rest
static void doProppatch(Conn &k, const Target &t) {
  String b = bodyString(k);
  if (t.root || !t.valid) return reply(k, t.root ? 403 : 404);
  struct stat st;
  if (t.rel != "/" && stat(t.real.c_str(), &st) != 0) return reply(k, 404);
  int i = b.indexOf("Win32LastModifiedTime");
  if (i >= 0) {
    int a = b.indexOf('>', i), z = b.indexOf('<', a);
    if (a > 0 && z > a) {
      time_t mt = parseHttpDate(b.substring(a + 1, z));
      if (mt > 0) {
        struct utimbuf u = {mt, mt};
        utime(t.real.c_str(), &u);
      }
    }
  }
  String r = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\" "
             "xmlns:Z=\"urn:schemas-microsoft-com:\"><D:response><D:href>";
  r += xmlEsc(urlEncode(hrefOf(t)));
  r += "</D:href><D:propstat><D:prop>";
  static const char *W[] = {"Win32CreationTime", "Win32LastAccessTime", "Win32LastModifiedTime", "Win32FileAttributes"};
  for (const char *w : W)
    if (b.indexOf(w) >= 0) r += String("<Z:") + w + "/>";
  r += "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
  reply(k, 207, r, "application/xml; charset=utf-8");
}

// ---------------------------------------------------------------- GET / HEAD
static void doGet(Conn &k, const Target &t) {
  discardBody(k);
  struct stat st;
  bool isDir = t.root || t.rel == "/" || (stat(t.real.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
  if (isDir) {  // simple HTML listing for browsers
    String h = "<!DOCTYPE html><meta charset=utf-8><title>ESP32-S3 WebDAV</title><body style='font-family:sans-serif'>"
               "<h3>" + xmlEsc(hrefOf(t)) + "</h3><ul>";
    if (t.root) {
      for (uint8_t i = 0; i < Storage::COUNT; i++)
        if (Storage::mounted(i)) h += String("<li><a href='/") + Storage::key(i) + "/'>" + Storage::key(i) + "/</a>";
    } else {
      DIR *d = opendir(t.rel == "/" ? Storage::mountPoint(t.drv) : t.real.c_str());
      String base = hrefOf(t);
      if (!base.endsWith("/")) base += "/";
      if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != nullptr) {
          if (e->d_name[0] == '.' && (!e->d_name[1] || e->d_name[1] == '.')) continue;
          bool cd = e->d_type == DT_DIR;
          h += "<li><a href='" + urlEncode(base + e->d_name) + (cd ? "/" : "") + "'>" + xmlEsc(e->d_name) +
               (cd ? "/" : "") + "</a>";
        }
        closedir(d);
      }
    }
    h += "</ul></body>";
    return reply(k, 200, h, "text/html; charset=utf-8");
  }
  if (!t.valid) return reply(k, 404);
  int fd = open(t.real.c_str(), O_RDONLY);
  if (fd < 0) return reply(k, 404, "not found");
  uint64_t size = st.st_size, from = 0, to = size ? size - 1 : 0;
  int code = 200;
  if (k.range.startsWith("bytes=") && size) {
    long long a = -1, b = -1;
    String r = k.range.substring(6);
    int dash = r.indexOf('-');
    if (dash >= 0) {
      if (dash > 0) a = atoll(r.substring(0, dash).c_str());
      if (dash + 1 < (int)r.length()) b = atoll(r.substring(dash + 1).c_str());
      if (a < 0 && b > 0) {  // suffix range
        a = size > (uint64_t)b ? size - b : 0;
        b = size - 1;
      }
      if (a >= 0 && (uint64_t)a < size) {
        from = a;
        to = (b >= a && (uint64_t)b < size) ? b : size - 1;
        code = 206;
      } else {
        close(fd);
        String ex = "Content-Range: bytes */" + String(size) + "\r\n";
        return reply(k, 416, "", "text/plain", ex.c_str());
      }
    }
  }
  String h = head(k, code);
  h += "Content-Type: ";
  h += mimeOf(t.rel);
  h += "\r\nContent-Length: " + String(to - from + 1);
  h += "\r\nLast-Modified: " + httpDate(st.st_mtime);
  h += "\r\nAccept-Ranges: bytes\r\n";
  if (code == 206) h += "Content-Range: bytes " + String(from) + "-" + String(to) + "/" + String(size) + "\r\n";
  h += "\r\n";
  sendStr(k, h);
  if (k.method == "HEAD" || !size) {
    close(fd);
    return;
  }
  if (from) lseek(fd, from, SEEK_SET);
  uint64_t left = to - from + 1;
  while (left) {
    int n = read(fd, k.buf, (size_t)min((uint64_t)IOBUF, left));
    if (n <= 0) {
      k.keep = false;
      break;
    }
    if (t.drv == Storage::FLASH) Storage::noteIo(t.drv, false, n);
    if (!sendAll(k, k.buf, n)) {
      k.keep = false;
      break;
    }
    left -= n;
  }
  close(fd);
}

// ---------------------------------------------------------------- PUT
static bool parentExists(const Target &t) {
  int s = t.rel.lastIndexOf('/');
  if (s <= 0) return true;
  struct stat st;
  String p = Storage::realPath(t.drv, t.rel.substring(0, s));
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static void doPut(Conn &k, const Target &t) {
  if (t.root || t.rel == "/") {
    discardBody(k);
    return reply(k, 405);
  }
  if (!t.valid) {
    k.keep = false;
    return reply(k, 503, "drive not mounted");
  }
  if (!parentExists(t)) {
    k.keep = false;
    return reply(k, 409, "parent folder missing");
  }
  uint64_t tot, fr;
  Storage::space(t.drv, tot, fr);
  if (k.clen > 0 && tot && (uint64_t)k.clen + 65536 > fr) {
    k.keep = false;
    return reply(k, 507, "not enough free space");
  }
  if (k.expect100) sendStr(k, "HTTP/1.1 100 Continue\r\n\r\n");
  struct stat st;
  bool existed = stat(t.real.c_str(), &st) == 0;
  if (existed && S_ISDIR(st.st_mode)) {
    discardBody(k);
    return reply(k, 405, "is a folder");
  }
  int fd = open(t.real.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) {
    k.keep = false;
    return reply(k, 500, "cannot create file");
  }
  bool wrOk = true;
  uint32_t bytes = 0;
  bool rdOk = readBody(k, [&](uint8_t *d, int n) {
    if (wrOk && write(fd, d, n) != n) wrOk = false;
    bytes += n;
    return true;  // keep draining so the connection stays in sync
  });
  close(fd);
  Storage::noteIo(t.drv, true, bytes);
  Storage::markDirty(t.drv);
  if (!rdOk) {
    unlink(t.real.c_str());
    k.keep = false;
    EventLog::add(2, "WebDAV: upload of %s interrupted", t.rel.c_str());
    return;
  }
  if (!wrOk) {
    unlink(t.real.c_str());
    return reply(k, 507, "write failed (disk full?)");
  }
  reply(k, existed ? 204 : 201);
}

// ---------------------------------------------------------------- COPY / MOVE
static bool copyFile(uint8_t sd, const String &src, uint8_t dd, const String &dst, uint8_t *buf) {
  int in = open(src.c_str(), O_RDONLY);
  if (in < 0) return false;
  int out = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out < 0) {
    close(in);
    return false;
  }
  bool good = true;
  uint32_t total = 0;
  int n;
  while ((n = read(in, buf, IOBUF)) > 0) {
    if (write(out, buf, n) != n) {
      good = false;
      break;
    }
    total += n;
  }
  if (n < 0) good = false;
  close(in);
  close(out);
  Storage::noteIo(sd, false, total);
  Storage::noteIo(dd, true, total);
  struct stat st;
  if (good && stat(src.c_str(), &st) == 0) {
    struct utimbuf u = {st.st_mtime, st.st_mtime};
    utime(dst.c_str(), &u);
  }
  if (!good) unlink(dst.c_str());
  return good;
}

static bool copyTree(uint8_t sd, const String &src, uint8_t dd, const String &dst, uint8_t *buf, int depth = 0) {
  struct stat st;
  if (stat(src.c_str(), &st) != 0) return false;
  if (!S_ISDIR(st.st_mode)) return copyFile(sd, src, dd, dst, buf);
  if (depth > 16) return false;
  mkdir(dst.c_str(), 0777);
  DIR *d = opendir(src.c_str());
  if (!d) return false;
  std::vector<String> names;
  struct dirent *e;
  while ((e = readdir(d)) != nullptr)
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
  closedir(d);
  bool good = true;
  for (auto &n : names) good &= copyTree(sd, src + "/" + n, dd, dst + "/" + n, buf, depth + 1);
  return good;
}

static void doCopyMove(Conn &k, const Target &t, bool move) {
  discardBody(k);
  if (t.root || !t.valid || t.rel == "/") return reply(k, 403);
  String d = k.dest;
  int p = d.indexOf("://");
  if (p >= 0) {
    int s = d.indexOf('/', p + 3);
    d = s >= 0 ? d.substring(s) : "/";
  }
  Target dt = mapPath(urlDecode(d));
  if (!dt.valid || dt.root || dt.rel == "/") return reply(k, 502, "bad destination");
  struct stat st;
  if (stat(t.real.c_str(), &st) != 0) return reply(k, 404);
  if (dt.drv == t.drv && (dt.rel == t.rel || dt.rel.startsWith(t.rel + "/"))) return reply(k, 403, "same path");
  if (!parentExists(dt)) return reply(k, 409, "destination folder missing");
  struct stat ds;
  bool exists = stat(dt.real.c_str(), &ds) == 0;
  if (exists) {
    if (k.overwrite == "F") return reply(k, 412);
    Storage::removeRecursive(dt.drv, dt.rel);
  }
  bool good;
  if (move && dt.drv == t.drv) {
    good = rename(t.real.c_str(), dt.real.c_str()) == 0;
  } else {
    good = copyTree(t.drv, t.real, dt.drv, dt.real, k.buf);
    if (good && move) good = Storage::removeRecursive(t.drv, t.rel);
  }
  Storage::markDirty(t.drv);
  Storage::markDirty(dt.drv);
  if (!good) return reply(k, 500, move ? "move failed" : "copy failed");
  reply(k, exists ? 204 : 201);
}

// ---------------------------------------------------------------- LOCK / misc
static void doLock(Conn &k, const Target &t) {
  String b = bodyString(k);
  if (!t.valid && !t.root) return reply(k, 404);
  int code = 200;
  if (!t.root && t.rel != "/") {
    struct stat st;
    if (stat(t.real.c_str(), &st) != 0) {  // lock-null: create an empty file
      if (!parentExists(t)) return reply(k, 409);
      int fd = open(t.real.c_str(), O_WRONLY | O_CREAT, 0666);
      if (fd >= 0) close(fd);
      code = 201;
    }
  }
  char tok[64];
  snprintf(tok, sizeof(tok), "opaquelocktoken:%08lx-%04lx-esp32", (unsigned long)esp_random(),
           (unsigned long)(esp_random() & 0xFFFF));
  String owner;
  int o1 = b.indexOf("owner>"), o2 = o1 >= 0 ? b.indexOf("</", o1) : -1;
  if (o1 >= 0 && o2 > o1) {
    owner = b.substring(o1 + 6, o2);
    // owner may contain nested <D:href>, keep it as is
    int h = b.indexOf("href>", o1);
    if (h > 0 && h < o2 + 20) {
      int he = b.indexOf("</", h);
      owner = "<D:href>" + b.substring(h + 5, he) + "</D:href>";
    }
  }
  String r = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
             "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>";
  if (owner.length()) r += "<D:owner>" + owner + "</D:owner>";
  r += "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>";
  r += tok;
  r += "</D:href></D:locktoken><D:lockroot><D:href>" + xmlEsc(urlEncode(hrefOf(t))) +
       "</D:href></D:lockroot></D:activelock></D:lockdiscovery></D:prop>";
  String ex = String("Lock-Token: <") + tok + ">\r\n";
  reply(k, code, r, "application/xml; charset=utf-8", ex.c_str());
}

static void doMkcol(Conn &k, const Target &t) {
  bool hasBody = k.clen > 0 || k.chunked;
  discardBody(k);
  if (hasBody) return reply(k, 415);
  if (t.root || t.rel == "/") return reply(k, 405);
  if (!t.valid) return reply(k, 503);
  struct stat st;
  if (stat(t.real.c_str(), &st) == 0) return reply(k, 405, "exists");
  if (!parentExists(t)) return reply(k, 409);
  if (mkdir(t.real.c_str(), 0777) != 0) return reply(k, 500);
  Storage::markDirty(t.drv);
  reply(k, 201);
}

static void doDelete(Conn &k, const Target &t) {
  discardBody(k);
  if (t.root || t.rel == "/") return reply(k, 403);
  if (!t.valid) return reply(k, 404);
  struct stat st;
  if (stat(t.real.c_str(), &st) != 0) return reply(k, 404);
  bool good = Storage::removeRecursive(t.drv, t.rel);
  Storage::markDirty(t.drv);
  reply(k, good ? 204 : 500);
}

// ---------------------------------------------------------------- request loop
static bool handleOne(Conn &k) {
  String line;
  do {  // skip stray empty lines between keep-alive requests
    if (!readLine(k, line, 20000)) return false;
  } while (!line.length());
  int a = line.indexOf(' '), b = line.lastIndexOf(' ');
  if (a <= 0 || b <= a) return false;
  k.method = line.substring(0, a);
  k.url = line.substring(a + 1, b);
  bool http10 = line.endsWith("1.0");
  k.clen = -1;
  k.chunked = k.expect100 = false;
  k.keep = !http10;
  k.depth = "1";
  k.dest = k.overwrite = k.range = "";
  String h;
  while (true) {
    if (!readLine(k, h)) return false;
    if (!h.length()) break;
    int c = h.indexOf(':');
    if (c <= 0) continue;
    String n = h.substring(0, c), v = h.substring(c + 1);
    n.toLowerCase();
    v.trim();
    if (n == "content-length") k.clen = atoll(v.c_str());
    else if (n == "transfer-encoding") k.chunked = v.equalsIgnoreCase("chunked");
    else if (n == "connection") {
      if (v.equalsIgnoreCase("close")) k.keep = false;
      else if (v.equalsIgnoreCase("keep-alive")) k.keep = true;
    } else if (n == "depth") k.depth = v;
    else if (n == "destination") k.dest = v;
    else if (n == "overwrite") k.overwrite = v;
    else if (n == "range") k.range = v;
    else if (n == "expect") k.expect100 = v.equalsIgnoreCase("100-continue");
  }
  s_reqs++;
  s_lastReq = millis();
  snprintf(s_lastLine, sizeof(s_lastLine), "%s %s", k.method.c_str(), k.url.c_str());

  String u = k.url;
  int q = u.indexOf('?');
  if (q >= 0) u = u.substring(0, q);
  if (u.startsWith("http://")) {  // absolute-form request target
    int s = u.indexOf('/', 7);
    u = s >= 0 ? u.substring(s) : "/";
  }
  k.path = urlDecode(u);
  Target t = mapPath(k.path);
  const String &m = k.method;

  if (m == "OPTIONS") {
    discardBody(k);
    reply(k, 200, "", "text/plain",
          "Allow: OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, PROPPATCH, MKCOL, MOVE, COPY, LOCK, UNLOCK\r\n");
  } else if (!t.valid && !t.root && m != "PUT" && m != "LOCK") {
    discardBody(k);
    reply(k, 404, "not found");
  } else if (m == "PROPFIND") doPropfind(k, t);
  else if (m == "GET" || m == "HEAD") doGet(k, t);
  else if (m == "PUT") doPut(k, t);
  else if (m == "DELETE") doDelete(k, t);
  else if (m == "MKCOL") doMkcol(k, t);
  else if (m == "MOVE") doCopyMove(k, t, true);
  else if (m == "COPY") doCopyMove(k, t, false);
  else if (m == "LOCK") doLock(k, t);
  else if (m == "UNLOCK") {
    discardBody(k);
    reply(k, 204);
  } else if (m == "PROPPATCH") doProppatch(k, t);
  else {
    discardBody(k);
    reply(k, 501);
  }
  return k.keep && k.c.connected();
}

static void worker(void *arg) {
  Conn *k = (Conn *)arg;
  k->buf = (uint8_t *)heap_caps_malloc(IOBUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!k->buf) k->buf = (uint8_t *)malloc(IOBUF);
  if (k->buf) {
    k->c.setNoDelay(true);
    while (s_en && handleOne(*k)) {
    }
  }
  k->c.stop();
  free(k->buf);
  delete k;
  s_workers--;
  vTaskDelete(nullptr);
}

static void listener(void *) {
  WiFiServer server(DAV_PORT);
  bool running = false;
  for (;;) {
    bool want = s_en && (WiFi.status() == WL_CONNECTED || WiFi.getMode() & WIFI_AP);
    if (want && !running) {
      server.begin();
      running = true;
    } else if (!want && running) {
      server.end();
      running = false;
    }
    if (!running || s_workers >= MAX_WORKERS) {
      delay(50);
      continue;
    }
    WiFiClient c = server.accept();
    if (!c) {
      delay(20);
      continue;
    }
    strlcpy(s_lastClient, c.remoteIP().toString().c_str(), sizeof(s_lastClient));
    Conn *k = new Conn();
    k->c = c;
    s_workers++;
    if (xTaskCreatePinnedToCore(worker, "dav", 10240, k, 2, nullptr, 1) != pdPASS) {
      s_workers--;
      k->c.stop();
      delete k;
    }
  }
}

void begin() {
  Preferences p;
  p.begin("pclink", true);
  s_en = p.getBool("dav", true);
  p.end();
  xTaskCreatePinnedToCore(listener, "dav_srv", 4096, nullptr, 2, nullptr, 1);
  EventLog::add(1, "WebDAV network drive %s on port %d", s_en ? "enabled" : "disabled", DAV_PORT);
}

void setEnabled(bool en) {
  s_en = en;
  Preferences p;
  p.begin("pclink", false);
  p.putBool("dav", en);
  p.end();
  EventLog::add(1, "WebDAV network drive %s", en ? "enabled" : "disabled");
}

bool enabled() { return s_en; }

void statusJson(JsonObject o) {
  o["en"] = (bool)s_en;
  o["port"] = DAV_PORT;
  o["conns"] = (int)s_workers;
  o["reqs"] = (uint32_t)s_reqs;
  o["rx"] = (uint64_t)s_rx;
  o["tx"] = (uint64_t)s_tx;
  o["ago"] = s_lastReq ? (long)((millis() - s_lastReq) / 1000) : -1L;
  o["client"] = s_lastClient;
  o["last"] = s_lastLine;
}

}  // namespace WebDav
