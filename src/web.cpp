/**
 * Settings web page.
 *
 *   GET  /             status + settings (or first-run password setup)
 *   GET  /status.json  status snapshot (same JSON as MQTT state)
 *   POST /setup        first run only: set the admin password
 *   POST /save         validate, store, reboot
 *   POST /reboot       reboot
 *   POST /reset        factory reset, reboot
 *   GET  /clients.json NTP clients seen since boot
 *   POST /clients/clear empty the client list
 *   POST /update       firmware upload (multipart; token in the query string)
 *   GET  /logs         log viewer (this boot + the previous boot's tail)
 *   GET  /favicon.svg  tab icon (also /favicon.ico; no auth)
 *   GET  /log.txt      log text from byte offset ?from= (X-Log-Next header)
 *
 * Authentication is HTTP Basic, user "admin", password checked against a
 * salted SHA-256 in NVS. Every POST also carries a per-boot random token,
 * so another web page open in the same browser can't submit forms here.
 * Basic auth is not encrypted: keep the page on a trusted/management VLAN.
 */

#include "log.h"
#include "web.h"

#include <ETH.h>
#include <Update.h>
#include <WebServer.h>
#include <mbedtls/base64.h>

#include "config.h"
#include "ntp_clients.h"
#include "ota.h"
#include "settings.h"
#include "status.h"

static WebServer server(80);
static char csrfToken[33];
static volatile int64_t rebootAtUs = 0; // 0 = no reboot pending

// ---------------------------------------------------------------- helpers

static String esc(const char *s) {
  String o;
  for (; *s; s++) {
    switch (*s) {
    case '&': o += F("&amp;"); break;
    case '<': o += F("&lt;"); break;
    case '>': o += F("&gt;"); break;
    case '"': o += F("&quot;"); break;
    case '\'': o += F("&#39;"); break;
    default: o += *s;
    }
  }
  return o;
}

static void copyStr(char *dst, size_t n, const String &src) {
  strncpy(dst, src.c_str(), n - 1);
  dst[n - 1] = '\0';
}

static void scheduleReboot(uint32_t ms) {
  rebootAtUs = esp_timer_get_time() + (int64_t)ms * 1000;
}

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Caesium Time Server</title>
<link rel="icon" type="image/svg+xml" href="/favicon.svg">
<style>
:root{--bg:#f6f7f9;--card:#fff;--fg:#1d2330;--mute:#667085;--line:#e4e7ec;--acc:#2f6fdb;--ok:#13804b;--warn:#b54708;--bad:#b42318}
@media (prefers-color-scheme:dark){:root{--bg:#111418;--card:#1a1f26;--fg:#e6e9ef;--mute:#98a2b3;--line:#2b323c;--acc:#6ea0ff;--ok:#47cd89;--warn:#fdb022;--bad:#f97066}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
main{max-width:1600px;margin:0 auto;padding:20px 16px 48px}
.cols{display:flex;flex-wrap:wrap;gap:14px;margin:0 0 14px}
.cols>*{flex:1 1 360px;min-width:0;margin:0}.cols>.wide{flex-grow:2}
.stack{display:flex;flex-direction:column;gap:14px}.stack>section{margin:0}.stack>section:last-child{flex-grow:1}
h1{font-size:22px;margin:0 0 4px}h2{font-size:15px;margin:0 0 12px;text-transform:uppercase;letter-spacing:.04em;color:var(--mute)}
.sub{color:var(--mute);margin:0 0 18px}
section{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px;margin:0 0 14px}
#status{display:flex;flex-direction:column;container-type:inline-size}
.grid{flex:1;display:grid;grid-template-columns:repeat(3,1fr);grid-auto-rows:1fr;gap:10px}
.grid>div{background:var(--bg);border:1px solid var(--line);border-radius:8px;padding:10px 14px;display:flex;flex-direction:column;justify-content:center;min-width:0}
@container (max-width:520px){.grid{grid-template-columns:repeat(2,1fr)}}
.k{font-size:12px;color:var(--mute)}.v{font-size:19px;font-weight:600;font-variant-numeric:tabular-nums}
.ok{color:var(--ok)}.warn{color:var(--warn)}.bad{color:var(--bad)}
label{display:block;font-size:13px;color:var(--mute);margin:10px 0 4px}
input[type=text],input[type=password],input[type=number]{width:100%;padding:8px 10px;border:1px solid var(--line);border-radius:7px;background:var(--bg);color:var(--fg);font:inherit}
.row{display:grid;grid-template-columns:1fr 1fr;gap:0 12px}
.chk{display:flex;gap:8px;align-items:center;margin:8px 0;color:var(--fg);font-size:15px}
.hint{font-size:12px;color:var(--mute);margin:4px 0 0}
button{font:inherit;padding:9px 16px;border-radius:7px;border:1px solid var(--acc);background:var(--acc);color:#fff;cursor:pointer}
button.sec{background:transparent;color:var(--fg);border-color:var(--line)}button.danger{background:transparent;color:var(--bad);border-color:var(--bad)}
.actions{display:flex;gap:10px;flex-wrap:wrap;align-items:center}
.msg{padding:10px 12px;border-radius:7px;margin:0 0 14px;border:1px solid var(--line)}
.msg.err{border-color:var(--bad);color:var(--bad)}.msg.okm{border-color:var(--ok);color:var(--ok)}
table{width:100%;border-collapse:collapse;font-size:14px;font-variant-numeric:tabular-nums}
td.mute{color:var(--mute)}
th{text-align:left;font-weight:500;color:var(--mute);font-size:12px;padding:6px 8px;border-bottom:1px solid var(--line)}
td{padding:6px 8px;border-bottom:1px solid var(--line)}.tbl{overflow-x:auto}
progress{width:100%;height:10px;margin:10px 0 4px}
a{color:var(--acc)}
pre.log{margin:0;max-height:70vh;overflow:auto;background:var(--bg);border:1px solid var(--line);border-radius:7px;padding:10px;font:12px/1.45 ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;white-space:pre-wrap;word-break:break-word}
.toolbar{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin:0 0 10px}
.toolbar input[type=text]{flex:1;min-width:140px}
details summary{cursor:pointer;color:var(--mute)}input[type=file]{font:inherit;margin:4px 0}
</style></head><body><main>
)HTML";

// Clock face on the accent blue. Served without auth so the browser tab gets
// it on the sign-in prompt too; also answers /favicon.ico for old habits.
static const char FAVICON_SVG[] PROGMEM =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 32 32\">"
    "<rect width=\"32\" height=\"32\" rx=\"7\" fill=\"#2f6fdb\"/>"
    "<circle cx=\"16\" cy=\"16\" r=\"10\" fill=\"none\" stroke=\"#fff\" "
    "stroke-width=\"2.5\"/><path d=\"M16 10v6l4 3\" fill=\"none\" "
    "stroke=\"#fff\" stroke-width=\"2.5\" stroke-linecap=\"round\" "
    "stroke-linejoin=\"round\"/></svg>";

static void handleFavicon() {
  server.sendHeader(F("Cache-Control"), F("max-age=604800"));
  server.send_P(200, "image/svg+xml", FAVICON_SVG);
}

static const char PAGE_TAIL[] PROGMEM = "</main></body></html>";

static void sendPage(int code, const String &body) {
  String page;
  page.reserve(strlen_P(PAGE_HEAD) + body.length() + 32);
  page += FPSTR(PAGE_HEAD);
  page += body;
  page += FPSTR(PAGE_TAIL);
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.sendHeader(F("X-Frame-Options"), F("DENY"));
  server.send(code, F("text/html; charset=utf-8"), page);
}

// ---------------------------------------------------------------- auth

static bool authorized() {
  const Settings &cfg = settings();
  if (!adminPasswordSet(cfg)) {
    return false;
  }
  String h = server.header(F("Authorization"));
  if (!h.startsWith(F("Basic "))) {
    return false;
  }
  String b64 = h.substring(6);
  unsigned char decoded[160];
  size_t outLen = 0;
  if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &outLen,
                            (const unsigned char *)b64.c_str(),
                            b64.length()) != 0) {
    return false;
  }
  decoded[outLen] = '\0';
  char *colon = strchr((char *)decoded, ':');
  if (!colon) {
    return false;
  }
  *colon = '\0';
  bool ok = strcmp((char *)decoded, "admin") == 0 &&
            checkAdminPassword(cfg, colon + 1);
  memset(decoded, 0, sizeof(decoded));
  return ok;
}

// Returns true if the request may proceed; otherwise has already responded.
static bool requireAuth() {
  if (!adminPasswordSet(settings())) {
    server.sendHeader(F("Location"), F("/"));
    server.send(303);
    return false;
  }
  if (authorized()) {
    return true;
  }
  if (server.hasHeader(F("Authorization"))) {
    delay(1000); // slow down password guessing (this task only)
  }
  server.sendHeader(F("WWW-Authenticate"),
                    F("Basic realm=\"Caesium (user: admin)\", charset=\"UTF-8\""));
  server.send(401, F("text/plain"), F("Authentication required"));
  return false;
}

static bool checkToken() {
  if (server.arg(F("token")) == csrfToken) {
    return true;
  }
  server.send(403, F("text/plain"),
              F("Form expired (the board rebooted). Go back and reload."));
  return false;
}

// ---------------------------------------------------------------- pages

static void field(String &o, const char *label, const char *name,
                  const char *value, const char *type = "text",
                  const char *hint = nullptr, const char *extra = "") {
  o += F("<label for=\"");
  o += name;
  o += F("\">");
  o += label;
  o += F("</label><input type=\"");
  o += type;
  o += F("\" id=\"");
  o += name;
  o += F("\" name=\"");
  o += name;
  o += F("\" value=\"");
  o += esc(value);
  o += F("\" ");
  o += extra;
  o += '>';
  if (hint) {
    o += F("<p class=\"hint\">");
    o += hint;
    o += F("</p>");
  }
}

static void numField(String &o, const char *label, const char *name,
                     uint32_t value, uint32_t min, uint32_t max,
                     const char *hint = nullptr) {
  char v[12], extra[48];
  snprintf(v, sizeof(v), "%lu", (unsigned long)value);
  snprintf(extra, sizeof(extra), "min=\"%lu\" max=\"%lu\" required",
           (unsigned long)min, (unsigned long)max);
  field(o, label, name, v, "number", hint, extra);
}

static void check(String &o, const char *label, const char *name, bool on,
                  const char *extra = "") {
  o += F("<label class=\"chk\"><input type=\"checkbox\" name=\"");
  o += name;
  o += F("\" value=\"1\" ");
  if (on) o += F("checked ");
  o += extra;
  o += '>';
  o += label;
  o += F("</label>");
}

static void hiddenToken(String &o) {
  o += F("<input type=\"hidden\" name=\"token\" value=\"");
  o += csrfToken;
  o += F("\">");
}

static void handleSetupPage(const char *error) {
  String o;
  o += F("<h1>Caesium Time Server</h1><p class=\"sub\">First-time setup</p>");
  if (error) {
    o += F("<div class=\"msg err\">");
    o += error;
    o += F("</div>");
  }
  o += F("<section><h2>Set an admin password</h2>"
         "<p>This protects the settings page. You'll sign in as "
         "<b>admin</b> with this password.</p>"
         "<form method=\"post\" action=\"/setup\">");
  hiddenToken(o);
  field(o, "Password (at least 8 characters)", "pw", "", "password", nullptr,
        "minlength=\"8\" maxlength=\"63\" required autocomplete=\"new-password\"");
  field(o, "Confirm password", "pw2", "", "password", nullptr,
        "minlength=\"8\" maxlength=\"63\" required autocomplete=\"new-password\"");
  o += F("<p></p><button type=\"submit\">Set password</button></form></section>");
  sendPage(error ? 400 : 200, o);
}

static void renderMain(const char *message, bool isError,
                       const Settings &shown) {
  String o;
  o.reserve(9000);
  o += F("<h1>Caesium Time Server</h1><p class=\"sub\">");
  o += esc(shown.hostname);
  o += F(" &middot; ");
  o += ETH.localIP().toString();
  o += F(" &middot; <a href=\"/logs\">Logs</a></p>");
  if (logResetUnexpected()) {
    o += F("<div class=\"msg err\">The last restart was unexpected (");
    o += logResetReason();
    o += F("). The <a href=\"/logs#previous\">previous boot's log</a> shows "
           "what happened just before.</div>");
  }
  if (message) {
    o += isError ? F("<div class=\"msg err\">") : F("<div class=\"msg okm\">");
    o += message;
    o += F("</div>");
  }

  // Status (filled and refreshed by the script at the bottom)
  o += F("<div class=\"cols\"><section class=\"wide\" id=\"status\"><h2>Status</h2><div class=\"grid\">"
         "<div><div class=\"k\">Serving</div><div class=\"v\" id=\"s_src\">&hellip;</div></div>"
         "<div><div class=\"k\">Stratum</div><div class=\"v\" id=\"s_str\">&hellip;</div></div>"
         "<div><div class=\"k\">GPS</div><div class=\"v\" id=\"s_gps\">&hellip;</div></div>"
         "<div><div class=\"k\">Internet upstream</div><div class=\"v\" id=\"s_up\">&hellip;</div></div>"
         "<div><div class=\"k\">MQTT</div><div class=\"v\" id=\"s_mqtt\">&hellip;</div></div>"
         "<div><div class=\"k\">NTP replies / uptime</div><div class=\"v\" id=\"s_up2\">&hellip;</div></div>"
         "</div><p class=\"hint\" id=\"s_gpsdiag\" style=\"display:none\"></p></section>");

  // Satellites per constellation (filled by the script; hidden without a GPS)
  o += F("<section id=\"satsec\" style=\"display:none\"><h2>Satellites</h2>"
         "<table><thead><tr><th>Constellation</th><th>Used</th><th>Heard</th>"
         "<th>Signal</th></tr></thead><tbody id=\"sats\"></tbody></table>"
         "<p class=\"hint\" id=\"satnote\"></p></section></div>");

  o += F("<form method=\"post\" action=\"/save\" id=\"cfg\" autocomplete=\"off\">");
  hiddenToken(o);

  // Settings in columns: network/GPS, MQTT, internet NTP
  o += F("<div class=\"cols\"><div class=\"stack\">");

  // Network
  o += F("<section><h2>Network</h2>");
  field(o, "Hostname", "hostname", shown.hostname, "text",
        "Sent to your DHCP server. Letters, digits and hyphens.",
        "maxlength=\"31\" required");
  check(o, "Get an address automatically (DHCP)", "dhcp", shown.dhcp,
        "id=\"dhcp\" onchange=\"ipToggle()\"");
  o += F("<div id=\"ipbox\"><div class=\"row\"><div>");
  field(o, "IP address", "ip", shown.ip, "text", nullptr,
        "placeholder=\"10.10.123.123\"");
  o += F("</div><div>");
  field(o, "Subnet mask", "subnet", shown.subnet, "text", nullptr,
        "placeholder=\"255.255.255.0\"");
  o += F("</div><div>");
  field(o, "Gateway", "gateway", shown.gateway);
  o += F("</div><div>");
  field(o, "DNS server", "dns1", shown.dns1, "text",
        "Blank = use the gateway.");
  o += F("</div><div>");
  field(o, "Second DNS server (optional)", "dns2", shown.dns2);
  o += F("</div></div></div></section>");

  // GPS
  o += F("<section><h2>GPS</h2>");
  check(o, "GPS module attached", "gps", shown.gpsEnabled);
  o += F("<p class=\"hint\">Off: the board doesn't look for a GPS module and "
         "serves internet time only.</p></section>");
  o += F("</div>");

  // MQTT
  o += F("<section><h2>MQTT</h2>");
  check(o, "Publish status to an MQTT broker", "mq", shown.mqttEnabled);
  o += F("<div class=\"row\"><div>");
  field(o, "Broker address", "mh", shown.mqttHost, "text", nullptr,
        "maxlength=\"63\"");
  o += F("</div><div>");
  numField(o, "Port", "mp", shown.mqttPort, 1, 65535);
  o += F("</div><div>");
  field(o, "Username (optional)", "mu", shown.mqttUser, "text", nullptr,
        "maxlength=\"63\"");
  o += F("</div><div>");
  field(o, "Password", "mw", "", "password",
        shown.mqttPass[0] ? "Saved. Leave blank to keep it." : "Optional.",
        "maxlength=\"63\" autocomplete=\"new-password\"");
  if (shown.mqttPass[0]) {
    check(o, "Clear saved password", "mwc", false);
  }
  o += F("</div></div>");
  field(o, "Base topic", "mt", shown.mqttTopic, "text",
        "State goes to &lt;base&gt;/state, availability to "
        "&lt;base&gt;/availability; send <code>reboot</code> to "
        "&lt;base&gt;/command to restart.",
        "maxlength=\"47\"");
  check(o, "Home Assistant discovery", "ha", shown.haDiscovery);
  check(o, "Allow restart over MQTT (Restart button in Home Assistant)", "mc",
        shown.mqttCommands);
  field(o, "Discovery prefix", "hp", shown.haPrefix, "text", nullptr,
        "maxlength=\"31\"");
  o += F("</section>");

  // Upstream NTP
  o += F("<section><h2>Internet NTP fallback</h2>");
  check(o, "Use internet NTP when GPS isn't available", "fb",
        shown.fallbackEnabled);
  for (int i = 0; i < SETTINGS_MAX_SERVERS; i++) {
    char lbl[24], nm[16];
    snprintf(lbl, sizeof(lbl), "Server %d", i + 1);
    snprintf(nm, sizeof(nm), "ntp%d", i);
    field(o, lbl, nm, shown.ntpServers[i], "text",
          i == SETTINGS_MAX_SERVERS - 1
              ? "Hostnames or IPv4, tried in turn. Blank slots are skipped. "
                "Avoid leap-smearing servers such as time.google.com."
              : nullptr,
          "maxlength=\"63\"");
  }
  o += F("<div class=\"row\"><div>");
  numField(o, "Poll interval when serving (s)", "pa", shown.pollActiveS, 16,
           3600);
  o += F("</div><div>");
  numField(o, "Poll interval on standby (s)", "pi", shown.pollIdleS, 64, 36000,
           "While GPS is serving.");
  o += F("</div></div>");
  numField(o, "Stop serving internet time after (s) without a new sample",
           "ma", shown.maxAgeS, 60, 86400);
  o += F("</section>");
  o += F("</div></form>");

  // NTP clients (table filled by script)
  o += F("<section id=\"clients\"><h2>NTP clients</h2><div class=\"tbl\">"
         "<table><thead><tr><th>Client</th><th>Requests</th><th>Polls every"
         "</th><th>Last seen</th><th>First seen</th><th>NTP</th></tr></thead>"
         "<tbody id=\"cl\"><tr><td colspan=\"6\">&hellip;</td></tr></tbody>"
         "</table></div><p class=\"hint\" id=\"clnote\">Clients that have "
         "asked for time since the board started.</p>"
         "<form method=\"post\" action=\"/clients/clear\">");
  hiddenToken(o);
  o += F("<button class=\"sec\" type=\"submit\">Clear list</button></form>"
         "</section>");

  // Firmware
  o += F("<div class=\"cols\"><section id=\"firmware\" class=\"wide\"><h2>Firmware</h2><p>Built ");
  o += firmwareBuildTime();
  o += F(" &middot; running from ");
  o += firmwareSlot();
  o += F("<br>Last restart: ");
  o += logResetReason();
  o += F(" &middot; <a href=\"/logs\">View logs</a></p>");
  if (otaPendingVerify()) {
    o += F("<p class=\"warn\">Just updated: this firmware confirms itself "
           "after a minute of running normally. If it crashes first, the "
           "board goes back to the previous version.</p>");
  }
  o += F("<form onsubmit=\"return upload()\"><label for=\"fw\">Upload "
         "<b>caesium-app-only.bin</b> (or <code>firmware.bin</code> from a "
         "PlatformIO build)</label><input type=\"file\" id=\"fw\" "
         "accept=\".bin\" required><progress id=\"fwbar\" max=\"100\" "
         "value=\"0\" hidden></progress><p class=\"hint\" id=\"fwmsg\">"
         "Settings are kept. The board reboots into the new firmware; if it "
         "fails to start properly it rolls back by itself. NTP replies may be "
         "a little slower during the upload.</p><div class=\"actions\">"
         "<button type=\"submit\" id=\"fwbtn\">Install firmware</button>"
         "</div></form></section>");

  // Maintenance. Outside the settings form, but the password field and
  // buttons belong to it through form="cfg": Save submits the settings,
  // Reboot and Factory reset post the same form elsewhere (their handlers
  // only look at the token). Save is the form's first button, so Enter in a
  // settings field saves.
  o += F("<section><h2>Maintenance</h2>");
  field(o, "New admin password (leave blank to keep the current one)", "np",
        "", "password", nullptr,
        "form=\"cfg\" minlength=\"8\" maxlength=\"63\" "
        "autocomplete=\"new-password\"");
  o += F("<div class=\"actions\" style=\"margin-top:14px\">"
         "<button type=\"submit\" form=\"cfg\">Save and reboot</button>"
         "<button class=\"sec\" type=\"submit\" form=\"cfg\" "
         "formaction=\"/reboot\" formnovalidate>Reboot</button>"
         "<button class=\"danger\" type=\"submit\" form=\"cfg\" "
         "formaction=\"/reset\" formnovalidate onclick=\"return "
         "confirm('Erase all settings, including the admin password, and "
         "reboot with defaults?')\">Factory reset</button></div>"
         "<p class=\"hint\">Save applies all the settings above and "
         "restarts; NTP service pauses for a few seconds. Locked out? Connect "
         "USB at 115200 baud and type <code>factory-reset</code>.</p>"
         "</section></div>");

  o += F(R"JS(<script>
function ipToggle(){document.getElementById('ipbox').style.display=document.getElementById('dhcp').checked?'none':'block'}
ipToggle();
function set(id,t,c){var e=document.getElementById(id);e.textContent=t;e.className='v'+(c?' '+c:'')}
function poll(){fetch('/status.json',{cache:'no-store'}).then(r=>r.json()).then(s=>{
set('s_src',{gps:'GPS',internet:'Internet',unsynchronized:'Not synced'}[s.source]||s.source,s.source=='gps'?'ok':s.source=='internet'?'warn':'bad');
set('s_str',s.stratum?String(s.stratum):'—');
set('s_gps',!s.gps_enabled?'Off':!s.gps_detected?'Not detected':s.gps_locked?'Locked, '+s.gps_satellites+' sats':s.gps_fix+', '+s.gps_satellites+' sats',s.gps_locked?'ok':s.gps_enabled?'warn':'');
var gd=document.getElementById('s_gpsdiag');gd.textContent=s.gps_diag?'GPS wiring check: '+s.gps_diag:'';gd.style.display=s.gps_diag?'':'none';
sats(s);
set('s_up',!s.fallback_enabled?'Off':s.fallback_valid?s.upstream+' ('+s.upstream_delay_ms+' ms)':'No sample yet',s.fallback_valid?'':'warn');
set('s_mqtt',!s.mqtt_enabled?'Off':s.mqtt_connected?'Connected':'Not connected',s.mqtt_enabled?(s.mqtt_connected?'ok':'bad'):'');
var u=s.uptime_s,d=Math.floor(u/86400),h=Math.floor(u%86400/3600),m=Math.floor(u%3600/60);
set('s_up2',s.ntp_responses+' / '+(d?d+'d ':'')+h+'h '+m+'m');
}).catch(()=>{})}
poll();setInterval(poll,5000);
function sats(s){var sec=document.getElementById('satsec'),c=s.constellations;sec.style.display=c?'':'none';if(!c)return;
var tb=document.getElementById('sats');tb.textContent='';var fresh=c.some(x=>'used' in x);
c.forEach(x=>{var tr=document.createElement('tr');cell(tr,x.name);
if(!x.enabled){cell(tr,'Off','mute');cell(tr,'');cell(tr,'')}
else if(!fresh){cell(tr,'…');cell(tr,'…');cell(tr,'…')}
else{cell(tr,String(x.used),x.used?'':'mute');cell(tr,String(x.heard),x.heard?'':'mute');cell(tr,x.used?x.cno+' dB-Hz':'—','mute')}
tb.appendChild(tr)});
document.getElementById('satnote').textContent=fresh?'Updated every 10 s. Signal is the average strength of the satellites in use; above 30 dB-Hz is good.':'Waiting for the first satellite report (every 10 s).'}
function ago(s){return s<90?s+' s':s<5400?Math.round(s/60)+' min':s<172800?Math.round(s/3600)+' h':Math.round(s/86400)+' d'}
function cell(tr,t,c){var td=document.createElement('td');td.textContent=t;if(c)td.className=c;tr.appendChild(td)}
function clients(){fetch('/clients.json',{cache:'no-store'}).then(r=>r.json()).then(d=>{
var b=document.getElementById('cl');b.textContent='';
if(!d.clients.length){var tr=document.createElement('tr');cell(tr,'No clients yet','');tr.firstChild.colSpan=6;b.appendChild(tr)}
d.clients.forEach(c=>{var tr=document.createElement('tr');cell(tr,c.ip);cell(tr,String(c.requests));
cell(tr,c.interval_s?ago(c.interval_s):'—');cell(tr,ago(c.last_s)+' ago',c.last_s>3600?'warn':'');cell(tr,ago(c.first_s)+' ago');
cell(tr,'v'+c.version+(c.synced?'':' (got unsynced)'),c.synced?'':'warn');b.appendChild(tr)});
document.getElementById('clnote').textContent=d.clients.length+' client'+(d.clients.length==1?'':'s')+' since the board started'+(d.evicted?' (list full: '+d.evicted+' oldest dropped)':'')+'.';
}).catch(()=>{})}
clients();setInterval(clients,10000);
function upload(){var f=document.getElementById('fw').files[0];if(!f)return false;
var m=document.getElementById('fwmsg'),bar=document.getElementById('fwbar'),btn=document.getElementById('fwbtn');
var x=new XMLHttpRequest();x.open('POST','/update?token=)JS");
  o += csrfToken;
  o += F(R"JS(');
x.upload.onprogress=e=>{if(e.lengthComputable){bar.value=e.loaded/e.total*100;m.textContent='Uploading… '+Math.round(bar.value)+'%'}};
x.onload=()=>{if(x.status==200){bar.value=100;m.className='hint ok';m.textContent='Installed. Rebooting into the new firmware…';
setTimeout(function t(){fetch('/status.json',{cache:'no-store'}).then(r=>{if(r.ok)location.href='/#firmware';else setTimeout(t,2000)}).catch(()=>setTimeout(t,2000))},8000)}
else{m.className='hint bad';m.textContent=x.responseText||('Upload failed ('+x.status+')');btn.disabled=false;bar.hidden=true}};
x.onerror=()=>{m.className='hint bad';m.textContent='Upload failed: connection lost.';btn.disabled=false};
var fd=new FormData();fd.append('firmware',f);bar.hidden=false;bar.value=0;btn.disabled=true;x.send(fd);return false}
</script>)JS");

  sendPage(isError ? 400 : 200, o);
}

static void handleRoot() {
  if (!adminPasswordSet(settings())) {
    handleSetupPage(nullptr);
    return;
  }
  if (!requireAuth()) return;
  renderMain(nullptr, false, settings());
}

static void handleStatus() {
  if (!requireAuth()) return;
  DeviceStatus st;
  getDeviceStatus(st);
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(200, F("application/json"), deviceStatusJson(st));
}

static void handleSetup() {
  if (adminPasswordSet(settings())) {
    server.send(403, F("text/plain"), F("Already set up"));
    return;
  }
  if (!checkToken()) return;
  String pw = server.arg(F("pw"));
  if (pw.length() < 8 || pw.length() > 63) {
    handleSetupPage("Use 8 to 63 characters.");
    return;
  }
  if (pw != server.arg(F("pw2"))) {
    handleSetupPage("The passwords don't match.");
    return;
  }
  Settings s = settings();
  setAdminPassword(s, pw.c_str());
  if (!saveSettings(s)) {
    handleSetupPage("Couldn't save to flash. Try again.");
    return;
  }
  applyAdminPassword(s);
  Log.println(F("[WEB] Admin password set"));
  server.sendHeader(F("Location"), F("/"));
  server.send(303);
}

// ---------------------------------------------------------------- validation

static bool validHostname(const String &h) {
  if (h.length() < 1 || h.length() > 31) return false;
  if (h[0] == '-' || h[h.length() - 1] == '-') return false;
  for (char c : h) {
    if (!isalnum((unsigned char)c) && c != '-') return false;
  }
  return true;
}

static bool validHost(const String &h) { // hostname or IPv4, may be empty
  if (h.length() > 63) return false;
  for (char c : h) {
    if (!isalnum((unsigned char)c) && c != '-' && c != '.') return false;
  }
  return true;
}

static bool validTopic(const String &t, size_t maxLen) {
  if (t.length() < 1 || t.length() > maxLen) return false;
  if (t[0] == '/' || t[t.length() - 1] == '/') return false;
  for (char c : t) {
    if (c == '+' || c == '#' || c == ' ' || (uint8_t)c < 0x21) return false;
  }
  return true;
}

static bool validIp(const String &s) {
  IPAddress a;
  return a.fromString(s);
}

static bool validMask(const String &s) {
  IPAddress a;
  if (!a.fromString(s)) return false;
  uint32_t m = ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) |
               ((uint32_t)a[2] << 8) | a[3];
  return m != 0 && ((~m + 1) & ~m) == 0; // contiguous ones, then zeros
}

static bool numArg(const char *name, uint32_t min, uint32_t max,
                   uint32_t &out) {
  String v = server.arg(name);
  v.trim();
  if (v.length() == 0 || v.length() > 10) return false;
  for (char c : v) {
    if (!isdigit((unsigned char)c)) return false;
  }
  unsigned long n = strtoul(v.c_str(), nullptr, 10);
  if (n < min || n > max) return false;
  out = n;
  return true;
}

static String trimmedArg(const char *name) {
  String v = server.arg(name);
  v.trim();
  return v;
}

static void handleSave() {
  if (!requireAuth() || !checkToken()) return;

  Settings s = settings();
  String err;

  String host = trimmedArg("hostname");
  if (!validHostname(host)) err += F("Hostname: letters, digits and hyphens only, up to 31.<br>");
  copyStr(s.hostname, sizeof(s.hostname), host);

  s.dhcp = server.hasArg(F("dhcp"));
  String ip = trimmedArg("ip"), mask = trimmedArg("subnet"),
         gw = trimmedArg("gateway"), d1 = trimmedArg("dns1"),
         d2 = trimmedArg("dns2");
  if (!s.dhcp) {
    if (!validIp(ip)) err += F("IP address isn't valid.<br>");
    if (!validMask(mask)) err += F("Subnet mask isn't valid.<br>");
    if (!validIp(gw)) err += F("Gateway isn't valid.<br>");
    if (d1.length() && !validIp(d1)) err += F("DNS server isn't valid.<br>");
    if (d2.length() && !validIp(d2)) err += F("Second DNS server isn't valid.<br>");
  }
  copyStr(s.ip, sizeof(s.ip), ip);
  copyStr(s.subnet, sizeof(s.subnet), mask);
  copyStr(s.gateway, sizeof(s.gateway), gw);
  copyStr(s.dns1, sizeof(s.dns1), d1);
  copyStr(s.dns2, sizeof(s.dns2), d2);

  s.gpsEnabled = server.hasArg(F("gps"));

  s.fallbackEnabled = server.hasArg(F("fb"));
  int servers = 0;
  for (int i = 0; i < SETTINGS_MAX_SERVERS; i++) {
    char nm[16];
    snprintf(nm, sizeof(nm), "ntp%d", i);
    String v = trimmedArg(nm);
    if (!validHost(v)) {
      err += F("NTP server ");
      err += String(i + 1);
      err += F(": hostname or IPv4 only.<br>");
    }
    if (v.length()) servers++;
    copyStr(s.ntpServers[i], sizeof(s.ntpServers[i]), v);
  }
  if (s.fallbackEnabled && servers == 0) err += F("Add at least one NTP server, or turn the fallback off.<br>");
  uint32_t n;
  if (numArg("pa", 16, 3600, n)) s.pollActiveS = n; else err += F("Poll interval when serving: 16 to 3600 s.<br>");
  if (numArg("pi", 64, 36000, n)) s.pollIdleS = n; else err += F("Poll interval on standby: 64 to 36000 s.<br>");
  if (numArg("ma", 60, 86400, n)) s.maxAgeS = n; else err += F("Maximum sample age: 60 to 86400 s.<br>");

  s.mqttEnabled = server.hasArg(F("mq"));
  String mh = trimmedArg("mh");
  if (!validHost(mh) || (s.mqttEnabled && mh.length() == 0)) err += F("MQTT broker: hostname or IPv4 required.<br>");
  copyStr(s.mqttHost, sizeof(s.mqttHost), mh);
  if (numArg("mp", 1, 65535, n)) s.mqttPort = n; else err += F("MQTT port: 1 to 65535.<br>");
  String mu = server.arg(F("mu"));
  if (mu.length() > 63) err += F("MQTT username is too long.<br>");
  copyStr(s.mqttUser, sizeof(s.mqttUser), mu);
  String mw = server.arg(F("mw"));
  if (mw.length() > 63) err += F("MQTT password is too long.<br>");
  if (server.hasArg(F("mwc"))) {
    s.mqttPass[0] = '\0';
  } else if (mw.length()) {
    copyStr(s.mqttPass, sizeof(s.mqttPass), mw);
  }
  String mt = trimmedArg("mt");
  if (!validTopic(mt, 47)) err += F("Base topic: no spaces, + or #, and no leading or trailing /.<br>");
  copyStr(s.mqttTopic, sizeof(s.mqttTopic), mt);
  s.haDiscovery = server.hasArg(F("ha"));
  s.mqttCommands = server.hasArg(F("mc"));
  String hp = trimmedArg("hp");
  if (!validTopic(hp, 31)) err += F("Discovery prefix: no spaces, + or #, and no leading or trailing /.<br>");
  copyStr(s.haPrefix, sizeof(s.haPrefix), hp);

  String np = server.arg(F("np"));
  if (np.length() && (np.length() < 8 || np.length() > 63)) err += F("New admin password: 8 to 63 characters.<br>");

  if (err.length()) {
    s.mqttPass[0] = settings().mqttPass[0] ? 'x' : '\0'; // only for "Saved." hint
    renderMain(err.c_str(), true, s);
    return;
  }
  if (np.length()) {
    setAdminPassword(s, np.c_str());
  }
  if (!saveSettings(s)) {
    renderMain("Couldn't save to flash. Nothing was changed.", true, s);
    return;
  }
  Log.println(F("[WEB] Settings saved, rebooting"));

  String addr = s.dhcp ? String() : String(s.ip);
  bool moved = !s.dhcp && addr != ETH.localIP().toString();
  String o = F("<h1>Saved</h1><section><p>Rebooting with the new settings. "
               "This takes about 10 seconds.</p>");
  if (moved) {
    o += F("<p>The board will move to <a href=\"http://");
    o += addr;
    o += F("/\">");
    o += addr;
    o += F("</a>.</p>");
  } else if (s.dhcp && !settings().dhcp) {
    o += F("<p>It will ask DHCP for an address, which may change. Check your "
           "DHCP leases or the USB serial log to find it.</p>");
  } else {
    o += F("<p>This page will reload by itself.</p>"
           "<script>setTimeout(()=>location.href='/',12000)</script>");
  }
  o += F("</section>");
  sendPage(200, o);
  scheduleReboot(1500);
}

static void handleReboot() {
  if (!requireAuth() || !checkToken()) return;
  sendPage(200, F("<h1>Rebooting</h1><section><p>Back in about 10 "
                  "seconds.</p><script>setTimeout(()=>location.href='/',12000)"
                  "</script></section>"));
  scheduleReboot(1000);
}

static void handleReset() {
  if (!requireAuth() || !checkToken()) return;
  factoryResetSettings();
  Log.println(F("[WEB] Factory reset requested, rebooting"));
  sendPage(200, F("<h1>Factory reset</h1><section><p>Settings erased. The "
                  "board is rebooting with defaults (DHCP, no admin password). "
                  "Find its new address in your DHCP leases or the USB serial "
                  "log, then set a new password.</p></section>"));
  scheduleReboot(1500);
}

// ---------------------------------------------------------------- clients

static void handleClients() {
  if (!requireAuth()) return;
  static NtpClientEntry list[NTP_CLIENT_SLOTS];
  size_t n = getNtpClients(list, NTP_CLIENT_SLOTS);
  int64_t now = esp_timer_get_time();
  String o;
  o.reserve(64 + n * 110);
  o += F("{\"evicted\":");
  o += String((unsigned long)getNtpClientEvictions());
  o += F(",\"clients\":[");
  for (size_t i = 0; i < n; i++) {
    const NtpClientEntry &c = list[i];
    char ip[16];
    const uint8_t *b = (const uint8_t *)&c.ip; // network byte order
    snprintf(ip, sizeof(ip), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    uint32_t interval = c.requests > 1
        ? (uint32_t)((c.lastUs - c.firstUs) / 1000000LL / (c.requests - 1))
        : 0;
    char row[160];
    snprintf(row, sizeof(row),
             "%s{\"ip\":\"%s\",\"requests\":%lu,\"first_s\":%lu,"
             "\"last_s\":%lu,\"interval_s\":%lu,\"version\":%u,"
             "\"synced\":%s}",
             i ? "," : "", ip, (unsigned long)c.requests,
             (unsigned long)((now - c.firstUs) / 1000000LL),
             (unsigned long)((now - c.lastUs) / 1000000LL),
             (unsigned long)interval, c.version, c.synced ? "true" : "false");
    o += row;
  }
  o += F("]}");
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.send(200, F("application/json"), o);
}

static void handleClientsClear() {
  if (!requireAuth() || !checkToken()) return;
  clearNtpClients();
  server.sendHeader(F("Location"), F("/#clients"));
  server.send(303);
}

// ---------------------------------------------------------------- firmware update

static bool otaAllowed = false;  // auth + token checked when the upload began
static String otaError;
static size_t otaBytes = 0;

static void otaFail(const char *msg) {
  if (otaError.length() == 0) otaError = msg;
  if (Update.isRunning()) Update.abort();
}

static void handleUpdateUpload() {
  HTTPUpload &up = server.upload();
  switch (up.status) {
  case UPLOAD_FILE_START:
    otaError = "";
    otaBytes = 0;
    otaAllowed = adminPasswordSet(settings()) && authorized() &&
                 server.arg(F("token")) == csrfToken;
    if (!otaAllowed) return; // body is read and discarded
    Log.printf("[OTA] Receiving %s\n", up.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      otaFail(Update.errorString());
    }
    break;
  case UPLOAD_FILE_WRITE:
    if (!otaAllowed || otaError.length()) return;
    if (otaBytes == 0) {
      const char *bad = checkFirmwareHeader(up.buf, up.currentSize);
      if (bad) {
        otaFail(bad);
        return;
      }
    }
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      otaFail(Update.errorString());
      return;
    }
    otaBytes += up.currentSize;
    break;
  case UPLOAD_FILE_END:
    if (!otaAllowed || otaError.length()) return;
    if (otaBytes == 0) {
      otaFail("The file was empty.");
    } else if (!Update.end(true)) { // verifies the image, then selects it
      otaFail(Update.errorString());
    }
    break;
  case UPLOAD_FILE_ABORTED:
    otaFail("The upload was interrupted.");
    break;
  }
}

static void handleUpdateDone() {
  if (!otaAllowed) {
    if (!requireAuth()) return;
    server.send(403, F("text/plain"),
                F("Form expired (the board rebooted). Reload the page and try "
                  "again."));
    return;
  }
  if (otaError.length()) {
    Log.printf("[OTA] Rejected: %s\n", otaError.c_str());
    server.send(400, F("text/plain"), otaError);
    return;
  }
  Log.printf("[OTA] Installed %u bytes, rebooting\n", (unsigned)otaBytes);
  server.send(200, F("text/plain"), F("OK"));
  scheduleReboot(1000);
}

// ---------------------------------------------------------------- logs

static void handleLogsPage() {
  if (!requireAuth()) return;
  String o;
  o.reserve(4000 + logPrevious().length() * 6 / 5);
  o += F("<h1>Logs</h1><p class=\"sub\">");
  o += esc(settings().hostname);
  o += F(" &middot; <a href=\"/\">Back to settings</a></p>"
         "<section><h2>This boot</h2><div class=\"toolbar\">"
         "<input type=\"text\" id=\"flt\" placeholder=\"Filter, e.g. GPS, "
         "FALLBACK, MQTT\" oninput=\"render()\">"
         "<button class=\"sec\" type=\"button\" id=\"pz\" "
         "onclick=\"togglePause()\">Pause</button>"
         "<label class=\"chk\" style=\"margin:0\"><input type=\"checkbox\" "
         "id=\"up\" onchange=\"render()\">Uptime</label>"
         "<a href=\"/log.txt?from=0&amp;download=1\">Download</a></div>"
         "<pre class=\"log\" id=\"log\">Loading&hellip;</pre>"
         "<p class=\"hint\" id=\"lognote\">Times are this computer's clock. "
         "The board keeps the most recent ~8 KB.</p></section>");

  o += F("<section id=\"previous\"><h2>Previous boot</h2><p>Ended by: <b");
  if (logResetUnexpected()) o += F(" class=\"bad\"");
  o += '>';
  o += logResetReason();
  o += F("</b></p>");
  if (logPrevious().length()) {
    o += F("<details");
    if (logResetUnexpected()) o += F(" open");
    o += F("><summary>Last ");
    o += String((unsigned long)logPrevious().length());
    o += F(" bytes before the restart (times are uptime of that boot)"
           "</summary><pre class=\"log\">");
    o += esc(logPrevious().c_str());
    o += F("</pre></details>");
  } else {
    o += F("<p class=\"hint\">Nothing kept: the board was powered off or "
           "this is the first boot with this firmware.</p>");
  }
  o += F("</section>");

  o += F(R"JS(<script>
var next=0,paused=false,lines=[],partial='',bootMs=0,MAX=3000;
var pre=document.getElementById('log');
function pad(n,w){n=String(n);while(n.length<w)n='0'+n;return n}
function stampToClock(l){
  if(document.getElementById('up').checked)return l;
  return l.replace(/^\[\s*(\d+)\.(\d{3})\] /,function(m,s,ms){
    var d=new Date(bootMs+(+s)*1000+(+ms));
    return '['+pad(d.getHours(),2)+':'+pad(d.getMinutes(),2)+':'+pad(d.getSeconds(),2)+'.'+pad(d.getMilliseconds(),3)+'] '});
}
function render(){
  var f=document.getElementById('flt').value.toLowerCase();
  var atBottom=pre.scrollHeight-pre.scrollTop-pre.clientHeight<30;
  var shown=lines.filter(function(l){return !f||l.toLowerCase().indexOf(f)>=0}).map(stampToClock);
  pre.textContent=shown.length?shown.join('\n'):(f?'No lines match.':'(empty)');
  if(atBottom)pre.scrollTop=pre.scrollHeight;
}
function poll(){
  if(paused){setTimeout(poll,2000);return}
  fetch('/log.txt?from='+next,{cache:'no-store'}).then(function(r){
    if(!r.ok)throw 0;
    var n=+r.headers.get('X-Log-Next'),first=+r.headers.get('X-Log-First'),up=+r.headers.get('X-Uptime-Ms');
    bootMs=Date.now()-up;
    if(next&&first>next)lines.push('--- older lines were dropped while the page was paused or away ---');
    next=n;return r.text();
  }).then(function(t){
    if(t){var parts=(partial+t).split('\n');partial=parts.pop();
      for(var i=0;i<parts.length;i++)lines.push(parts[i].replace(/\r$/,''));
      if(lines.length>MAX)lines=lines.slice(lines.length-MAX);render();}
    else if(!lines.length)render();
    setTimeout(poll,2000);
  }).catch(function(){document.getElementById('lognote').textContent='Lost contact with the board; retrying…';setTimeout(poll,4000)});
}
function togglePause(){paused=!paused;document.getElementById('pz').textContent=paused?'Resume':'Pause'}
poll();
</script>)JS");
  sendPage(200, o);
}

static void handleLogText() {
  if (!requireAuth()) return;
  uint32_t from = (uint32_t)strtoul(server.arg(F("from")).c_str(), nullptr, 10);
  String text;
  uint32_t next = 0, first = 0;
  logRead(from, text, next, first);
  server.sendHeader(F("Cache-Control"), F("no-store"));
  server.sendHeader(F("X-Log-Next"), String((unsigned long)next));
  server.sendHeader(F("X-Log-First"), String((unsigned long)first));
  server.sendHeader(F("X-Uptime-Ms"),
                    String((unsigned long)(esp_timer_get_time() / 1000)));
  if (server.hasArg(F("download"))) {
    server.sendHeader(F("Content-Disposition"),
                      F("attachment; filename=\"caesium-log.txt\""));
  }
  server.send(200, F("text/plain; charset=utf-8"), text);
}

// ---------------------------------------------------------------- serial console

static void serialConsole() {
  static char line[48];
  static size_t len = 0;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      line[len] = '\0';
      len = 0;
      if (line[0] == '\0') continue;
      if (strcmp(line, "factory-reset") == 0) {
        Log.println(F("[CONSOLE] Erasing settings and rebooting..."));
        factoryResetSettings();
        scheduleReboot(500);
      } else if (strcmp(line, "reboot") == 0) {
        Log.println(F("[CONSOLE] Rebooting..."));
        scheduleReboot(500);
      } else if (strcmp(line, "status") == 0) {
        DeviceStatus st;
        getDeviceStatus(st);
        Log.println(deviceStatusJson(st));
      } else {
        Log.println(F("[CONSOLE] Commands: status, reboot, factory-reset"));
      }
    } else if (len < sizeof(line) - 1) {
      line[len++] = c;
    }
  }
}

// ---------------------------------------------------------------- task

static void webTask(void *) {
  for (;;) {
    server.handleClient();
    serialConsole();
    if (rebootAtUs != 0 && esp_timer_get_time() >= rebootAtUs) {
      ESP.restart();
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void startWebServer() {
  static bool started = false;
  if (started) return;
  started = true;

  uint8_t r[16];
  esp_fill_random(r, sizeof(r));
  for (int i = 0; i < 16; i++) {
    snprintf(&csrfToken[i * 2], 3, "%02x", r[i]);
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/status.json", HTTP_GET, handleStatus);
  server.on("/setup", HTTP_POST, handleSetup);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/reboot", HTTP_POST, handleReboot);
  server.on("/reset", HTTP_POST, handleReset);
  server.on("/clients.json", HTTP_GET, handleClients);
  server.on("/clients/clear", HTTP_POST, handleClientsClear);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/logs", HTTP_GET, handleLogsPage);
  server.on("/log.txt", HTTP_GET, handleLogText);
  server.on("/favicon.svg", HTTP_GET, handleFavicon);
  server.on("/favicon.ico", HTTP_GET, handleFavicon);
  server.onNotFound([]() { server.send(404, F("text/plain"), F("Not found")); });
  server.begin();

  // Core 0, priority 1: below the fallback client (2) and far below lwIP's
  // tcpip_thread, so NTP replies are never queued behind a page render.
  xTaskCreatePinnedToCore(webTask, "web", 8192, NULL, 1, NULL, 0);
}
