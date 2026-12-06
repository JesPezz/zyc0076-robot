// ZYC0076 — ESP32-CAM: puente Bluetooth (mando FF01) -> UNO, control por WiFi,
// camara MJPEG y OTA por release de GitHub. El UNO corre el sketch del kit:
// paquetes de 3 bytes 0xA5 <orden> 0x5A @115200.
#include "sdkconfig.h"

#include <Arduino.h>
#include <Bluepad32.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "driver/ledc.h"
#include "esp_sleep.h"
#include "web.h"
#include <Preferences.h>  // copia del log a NVS cuando el arranque viene de un crash
#include <strings.h>      // strncasecmp del handshake WebSocket
#include <esp_heap_caps.h>  // buffers de log en PSRAM
#include <mbedtls/sha1.h>    // Sec-WebSocket-Accept (ya enlazado por el TLS)
#include <mbedtls/base64.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Registro: se define mas abajo (necesita g_unoBusy), pero se usa desde el
// arranque y desde el enlace con el UNO, asi que va declarado aqui.
static void logf(const char* fmt, ...);
static void logt(const char* tag, const char* fmt, ...);

// ---------------------------------------------------------------- enlace UNO
#define UNO_HDR 0xA5
#define UNO_TAIL 0x5A
#define LED_PIN 4   // flash/iluminacion del ESP32-CAM, activo en HIGH
#define UNO_RST_PIN 15  // cable al RESET del UNO: la OTA del UNO lo pulsa aqui
                        // (la serigrafia del cabezal no coincide: el pin que
                        //  reinicia de verdad es el 15, comprobado con /unoprobe)

enum : uint8_t {
    O_STOP = 0, O_FWD = 92, O_BACK = 163, O_LEFT = 149, O_RIGHT = 106,
    O_UPLEFT = 20, O_DOWNLEFT = 129, O_UPRIGHT = 72, O_DOWNRIGHT = 34,
    O_CCW = 172, O_CW = 83,
    O_M1 = 25, O_M2 = 26, O_M3 = 27, O_M4 = 28,
    O_SVL = 230, O_SVR = 231, O_SVC = 232,
    O_UNOOTA = 254          // el UNO salta a su bootloader (optiboot) para programarse
};

// Contadores de diagnostico (se sirven en /diag y en el latido del log).
static uint32_t g_unoTx = 0;       // paquetes escritos al UNO
static uint32_t g_orders = 0;      // cambios de orden (no keepalives)
static uint32_t g_wifiReconn = 0;  // enlaces WiFi conseguidos
static uint32_t g_loopMaxUs = 0;   // peor vuelta del loop() en la ventana del latido

static inline void unoSend(uint8_t order) {
    uint8_t p[3] = {UNO_HDR, order, UNO_TAIL};
    g_unoTx++;
    Serial.write(p, 3);
}

// Aviso visible moviendo el servo: barre a un lado, al otro y vuelve al centro.
static void gestoOta() {
    // un solo barrido de servo y un destello suave: aviso de inicio y fin de OTA
    for (int i = 0; i < 45; i++) { unoSend(O_SVL); delay(20); }
    for (int i = 0; i < 45; i++) { unoSend(O_SVR); delay(20); }
    unoSend(O_SVC);
    digitalWrite(LED_PIN, HIGH); delay(600);
    digitalWrite(LED_PIN, LOW);
}

// ---------------------------------------------------------------------- red
struct Net { const char* ssid; const char* pass; };
static const Net NETS[] = {
    {"INFINITUM181E", "zKYRN3FFC7"},
    {"INFINITUM181E_EXT", "chonaverijas"},  // repetidor de casa: solo cuando esta al alcance
    {"TP-Link_BF0C", "Chonaverijas02"},
};

#define OTA_HOST "zyc0076"
#define OTA_PASS "zyc0076"

// ------------------------------------------------------------------- estado
ControllerPtr myControllers[BP32_MAX_GAMEPADS];
static uint8_t g_order = O_STOP;
static unsigned long g_remoteMs = 0;  // ultima orden recibida por WiFi
static bool g_unoBusy = false;        // OTA del UNO en curso: no enviar nada al UART0

static const char* ordenNombre(uint8_t o) {
    switch (o) {
        case O_STOP: return "STOP";      case O_FWD: return "FWD";
        case O_BACK: return "BACK";      case O_LEFT: return "LEFT";
        case O_RIGHT: return "RIGHT";    case O_UPLEFT: return "UPLEFT";
        case O_DOWNLEFT: return "DOWNLEFT"; case O_UPRIGHT: return "UPRIGHT";
        case O_DOWNRIGHT: return "DOWNRIGHT"; case O_CCW: return "CCW";
        case O_CW: return "CW";          case O_M1: return "MOD1";
        case O_M2: return "MOD2";        case O_M3: return "MOD3";
        case O_M4: return "MOD4";        case O_SVL: return "SVL";
        case O_SVR: return "SVR";        case O_SVC: return "SVC";
        case O_UNOOTA: return "UNOOTA";  default: return "?";
    }
}

static inline void unoOrder(uint8_t o) {
    if (o == g_order) return;
    g_orders++;
    logt("uno", "-> %u %s", (unsigned)o, ordenNombre(o));
    g_order = o;
    unoSend(o);
}

void onConnectedController(ControllerPtr ctl) {
    for (auto& c : myControllers) if (!c) { c = ctl; return; }
}
void onDisconnectedController(ControllerPtr ctl) {
    for (auto& c : myControllers) if (c == ctl) c = nullptr;
    unoOrder(O_STOP);
}

// ------------------------------------------------------------- mando -> orden
#define DEAD 200  // ejes en -511..512

void processGamepad(ControllerPtr ctl) {
    int lx = ctl->axisX(), ly = ctl->axisY(), rx = ctl->axisRX();
    uint8_t o;

    if (ctl->x())                o = O_M2;   // X  -> modelo 2 (obstaculos)
    else if (ctl->y())           o = O_M3;   // Y  -> modelo 3 (seguir)
    else if (ctl->brake() > 500) o = O_M4;   // LT -> modelo 4 (linea)
    else if (ctl->b())           o = O_M1;   // B  -> modelo 1 (manual)
    else if (ctl->a())           o = O_STOP; // A  -> parar
    else if (ly < -DEAD)         o = O_FWD;
    else if (ly > DEAD)          o = O_BACK;
    else if (lx < -DEAD)         o = O_CCW;
    else if (lx > DEAD)          o = O_CW;
    else if (rx < -DEAD)         o = O_LEFT;
    else if (rx > DEAD)          o = O_RIGHT;
    else if (ctl->l1())          o = O_SVL;  // LB -> servo izquierda
    else if (ctl->r1())          o = O_SVR;  // RB -> servo derecha
    else if (ctl->throttle() > 500) o = O_SVC; // RT -> centrar servo
    else                         o = O_STOP;

    unoOrder(o);
}

void processControllers() {
    bool any = false;
    for (auto c : myControllers) {
        if (c && c->isConnected() && c->hasData() && c->isGamepad()) {
            processGamepad(c);
            any = true;
        }
    }
    // sin mando: solo paramos si nadie manda por WiFi (concesion de 700 ms)
    if (!any && !g_unoBusy && millis() - g_remoteMs > 700) unoOrder(O_STOP);
}

// -------------------------------------------------------------------- camara
#define PWDN_GPIO_NUM   32
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM    0
#define SIOD_GPIO_NUM   26
#define SIOC_GPIO_NUM   27
#define Y9_GPIO_NUM     35
#define Y8_GPIO_NUM     34
#define Y7_GPIO_NUM     39
#define Y6_GPIO_NUM     36
#define Y5_GPIO_NUM     21
#define Y4_GPIO_NUM     19
#define Y3_GPIO_NUM     18
#define Y2_GPIO_NUM      5
#define VSYNC_GPIO_NUM  25
#define HREF_GPIO_NUM   23
#define PCLK_GPIO_NUM   22

#define PART_BOUNDARY "123456789000000000000987654321"

static WebServer uiServer(80);   // pagina + control + OTA
static WebServer camServer(81);  // solo el stream MJPEG

static bool g_camOk = false;

static bool cameraInit() {
    camera_config_t c = {};
    c.ledc_channel = LEDC_CHANNEL_0;
    c.ledc_timer = LEDC_TIMER_0;
    c.pin_pwdn = PWDN_GPIO_NUM;
    c.pin_reset = RESET_GPIO_NUM;
    c.pin_xclk = XCLK_GPIO_NUM;
    c.pin_sccb_sda = SIOD_GPIO_NUM;
    c.pin_sccb_scl = SIOC_GPIO_NUM;
    c.pin_d7 = Y9_GPIO_NUM;
    c.pin_d6 = Y8_GPIO_NUM;
    c.pin_d5 = Y7_GPIO_NUM;
    c.pin_d4 = Y6_GPIO_NUM;
    c.pin_d3 = Y5_GPIO_NUM;
    c.pin_d2 = Y4_GPIO_NUM;
    c.pin_d1 = Y3_GPIO_NUM;
    c.pin_d0 = Y2_GPIO_NUM;
    c.pin_vsync = VSYNC_GPIO_NUM;
    c.pin_href = HREF_GPIO_NUM;
    c.pin_pclk = PCLK_GPIO_NUM;
    c.xclk_freq_hz = 20000000;
    c.pixel_format = PIXFORMAT_RGB565;  // el sensor GC2145 no tiene JPEG por hardware
    c.frame_size = FRAMESIZE_QVGA;   // 320x240: poco ancho de banda
    c.jpeg_quality = 12;
    c.fb_count = 2;
    c.fb_location = CAMERA_FB_IN_PSRAM;
    c.grab_mode = CAMERA_GRAB_LATEST;
    return esp_camera_init(&c) == ESP_OK;
}

static void streamHandler() {
    logt("cam", "stream: entrada");
    WiFiClient client = camServer.client();
    client.setNoDelay(true);
    client.print(F("HTTP/1.1 200 OK\r\n"
                   "Access-Control-Allow-Origin: *\r\n"
                   "Content-Type: multipart/x-mixed-replace; boundary=" PART_BOUNDARY "\r\n\r\n"));
    int n = 0;
    while (client.connected()) {
        camera_fb_t* fb = esp_camera_fb_get();
        if (!fb) { logt("cam", "stream: fb NULL"); break; }
        if (n == 0) logt("cam", "stream: fb len=%u fmt=%u %ux%u", (unsigned)fb->len, (unsigned)fb->format, fb->width, fb->height);
        uint8_t* jpg = nullptr;
        size_t len = 0;
        bool ok = frame2jpg(fb, 16, &jpg, &len);  // JPEG por software (RGB565); q16 = frames ~30% menores
        esp_camera_fb_return(fb);
        if (n == 0) logt("cam", "stream: frame2jpg=%d len=%u", (int)ok, (unsigned)len);
        n++;
        if (!ok) break;
        client.printf("--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                      PART_BOUNDARY, (unsigned)len);
        client.write(jpg, len);
        client.print("\r\n");
        free(jpg);
        if (!client.connected()) break;
        delay(1);
    }
    client.stop();
}

static void camTask(void*) {
    for (;;) {
        // sin WiFi no hay lwip: handleClient() antes de tcpip_init dispara un assert
        if (WiFi.status() == WL_CONNECTED) camServer.handleClient();
        delay(2);
    }
}

static void camBegin() {
    camServer.on("/stream", HTTP_GET, streamHandler);
    camServer.begin();
    xTaskCreatePinnedToCore(camTask, "cam", 8192, nullptr, 1, nullptr, 1);
}

// ----------------------------------------------------------------- wifi/ota
// v1.35: el primer intento se hace en setup() y bloquea (lwip debe estar listo
// antes de la tarea de la camara). Antes, si ese intento fallaba, el robot se
// quedaba SIN red hasta reiniciar: el latido imprimia wifi=6 e ip=0.0.0.0 y no
// habia forma de entrar (pasaba a -65 dBm). Ahora loop() reintenta solo.
#define WIFI_RETRY_MS 30000     // cada cuanto se relanza el intento si no hay enlace
#define WIFI_TRIES_PER_NET 3    // intentos en la MISMA red antes de pasar a la siguiente
static uint8_t g_netIdx = 0;    // red que probara el proximo reintento (cicla NETS[])
static uint8_t g_netTries = 0;  // intentos hechos en g_netIdx
static bool g_netUp = false;    // servidores ya levantados (arranque o reintento tardio)

static void wifiConnect() {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);  // modem sleep anade ~100 ms de latencia al stream MJPEG
    // v1.32: se prueban en el ORDEN de NETS[] (INFINITUM181E primero). Antes se
    // ordenaban por RSSI y el robot se enganchaba al TP-Link porque llegaba mas
    // fuerte: ese AP es otro router con otra subred y el robot quedaba fuera de
    // la red donde esta la Pi. La prioridad manda sobre la senal.
    const int N = sizeof(NETS) / sizeof(NETS[0]);
    for (int j = 0; j < N; j++) {
        const Net& n2 = NETS[j];
        WiFi.begin(n2.ssid, n2.pass);
        unsigned long t0 = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < 8000) delay(100);
        if (WiFi.status() == WL_CONNECTED) return;
        WiFi.disconnect();
    }
}

// No bloqueante: lanza la asociacion y vuelve. Si a los 30 s sigue sin enlace,
// se repite la MISMA red hasta 3 veces y solo entonces se pasa a la siguiente.
// Asi un fallo en el arranque no deja al robot sin red para siempre (bug hasta
// v1.34: solo se intentaba en setup()).
static void wifiRetry() {
    static unsigned long last = 0;
    if (WiFi.status() == WL_CONNECTED || millis() - last < WIFI_RETRY_MS) return;
    last = millis();
    if (g_netTries >= WIFI_TRIES_PER_NET) {
        g_netTries = 0;
        g_netIdx = (g_netIdx + 1) % (sizeof(NETS) / sizeof(NETS[0]));
    }
    g_netTries++;
    const Net& n2 = NETS[g_netIdx];
    // v1.38: sin disconnect/mode previos el driver no completa la asociacion al
    // cambiar de SSID: rotaba de red cada 20 s y se quedaba en wifi=6 para siempre.
    WiFi.disconnect();
    WiFi.mode(WIFI_STA);
    delay(100);
    WiFi.begin(n2.ssid, n2.pass);
    WiFi.setSleep(false);  // v1.42: setSleep no sobrevive al disconnect/mode de arriba
    logt("wifi", "reintento %u/%d con %s", (unsigned)g_netTries, WIFI_TRIES_PER_NET, n2.ssid);
}

static void otaBegin() {
    ArduinoOTA.setHostname(OTA_HOST);
    ArduinoOTA.setPassword(OTA_PASS);
    ArduinoOTA.begin();
}

// ------------------------------------------------------------ OTA por release
// Al arrancar se consulta el ultimo release de GitHub; si su tag es mayor que
// FW_VERSION se descarga el asset GH_ASSET y se flashea. No hace falta cable ni
// subir nada al dispositivo: basta publicar un release nuevo.
#define FW_VERSION "1.45"
#define GH_REPO "JesPezz/zyc0076-robot"
#define GH_ASSET "firmware.bin"
#define UNO_ASSET_HEX "uno.hex"   // sketch del UNO ya compilado
#define UNO_ASSET_VER "uno.txt"   // version que ese .hex deja en el UNO (el marcador " Vn")

// "v1.10" -> 1010, "1.0" -> 1000. Si el tag no parsea devuelve 0 (no actualiza).
static int versionNum(const String& v) {
    int maj = 0, min = 0;
    const char* s = v.c_str();
    if (*s == 'v' || *s == 'V') s++;
    sscanf(s, "%d.%d", &maj, &min);
    return maj * 1000 + min;
}

// Devuelve la URL del asset del ultimo release si es mas nuevo, o "" si no.
// Diagnostico del TLS: separa "no llego" (TCP) de "no negocio" (handshake) y saca
// el error de mbedTLS. Se llama antes y despues de inicializar la camara: si el
// handshake solo falla despues, el culpable es el heap que deja la camara.
static void tlsProbe() {
    WiFiClient plain;
    bool tcp = plain.connect("api.github.com", 443);
    logt("tls", "TCP=%d heap=%u max=%u", (int)tcp, (unsigned)ESP.getFreeHeap(),
         (unsigned)ESP.getMaxAllocHeap());
    if (tcp) plain.stop();

    WiFiClientSecure c;
    c.setInsecure();
    unsigned long t0 = millis();
    bool ok = c.connect("api.github.com", 443);
    char err[160] = {0};
    int e = c.lastError(err, sizeof(err));
    logt("tls", "handshake=%d en %lums err=%d [%s] heap=%u max=%u",
         (int)ok, millis() - t0, e, err, (unsigned)ESP.getFreeHeap(),
         (unsigned)ESP.getMaxAllocHeap());
    if (ok) c.stop();
}

// GET a la API de GitHub con reintentos. Justo despues de asociarse el DNS o la
// ruta pueden no estar listos y GET() devuelve -1 (que es lo mismo para DNS roto
// que para TCP rechazado), asi que se resuelve el nombre antes y se reintenta.
static bool githubGet(const String& url, String& body) {
    for (int intento = 0; intento < 3; intento++) {
        IPAddress ip;
        if (!WiFi.hostByName("api.github.com", ip)) {
            logt("ota", "no resuelve api.github.com (intento %d)", intento + 1);
            delay(800);
            continue;
        }
        WiFiClientSecure client;
        client.setInsecure();  // ponytail: no valida el certificado (robot personal); pinear la CA si hace falta
        HTTPClient https;
        if (!https.begin(client, url)) { delay(800); continue; }
        https.addHeader("User-Agent", "zyc0076");
        https.addHeader("Accept", "application/vnd.github+json");
        https.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);  // los assets viven en github.com y redirigen
        https.setTimeout(10);  // v1.45: sin timeout, un GitHub mudo dejaba el arranque colgado en GET()
        int code = https.GET();
        if (code == HTTP_CODE_OK) {
            body = https.getString();
            https.end();
            return true;
        }
        logt("ota", "GitHub HTTP %d (intento %d)", code, intento + 1);
        https.end();
        delay(800);
    }
    return false;
}

// Un release lleva tres assets: firmware.bin (ESP32), uno.hex (UNO) y uno.txt
// (version que ese .hex deja en el UNO). Se piden todos de una vez: cada GET
// son ~2 s de TLS y el robot solo tiene un momento bueno al arrancar.
struct Release {
    String tag;
    String espUrl;
    String unoHexUrl;
    String unoVerUrl;
};

static bool releaseFetch(Release& r) {
    static const char TAG_KEY[] = "\"tag_name\":\"";
    static const char URL_KEY[] = "\"browser_download_url\":\"";

    String body;
    String api = String("https://api.github.com/repos/") + GH_REPO + "/releases/latest";
    if (!githubGet(api, body)) return false;

    int p = body.indexOf(TAG_KEY);
    if (p < 0) return false;
    p += strlen(TAG_KEY);
    r.tag = body.substring(p, body.indexOf('"', p));

    for (int q = body.indexOf(URL_KEY); q >= 0; q = body.indexOf(URL_KEY, q + 1)) {
        q += strlen(URL_KEY);
        String u = body.substring(q, body.indexOf('"', q));
        if (u.endsWith("/" GH_ASSET)) r.espUrl = u;
        else if (u.endsWith("/" UNO_ASSET_HEX)) r.unoHexUrl = u;
        else if (u.endsWith("/" UNO_ASSET_VER)) r.unoVerUrl = u;
    }
    return true;
}

static void otaDesdeRelease() {
    BP32.enableNewBluetoothConnections(false);  // el escaneo BT se come aire del WiFi
    Release rel;
    if (!releaseFetch(rel) || versionNum(rel.tag) <= versionNum(FW_VERSION)) {
        logt("ota", "al dia (%s <= v%s)", rel.tag.c_str(), FW_VERSION);
        BP32.enableNewBluetoothConnections(true);
        return;
    }
    String url = rel.espUrl;
    if (url.isEmpty()) {
        logt("ota", "release %s sin %s", rel.tag.c_str(), GH_ASSET);
        BP32.enableNewBluetoothConnections(true);
        return;
    }

    logt("ota", "actualizando desde %s", url.c_str());
    logt("ota", "antes del TLS: heap=%u max=%u int_max=%u psram=%u", (unsigned)ESP.getFreeHeap(),
         (unsigned)ESP.getMaxAllocHeap(),
         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
         (unsigned)ESP.getFreePsram());
    unoSend(O_STOP);  // el UNO mantiene la ultima orden: parar antes del bloqueo
    g_order = O_STOP;
    gestoOta();       // aviso: empieza la actualizacion

    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient https;
    if (!https.begin(client, url)) {
        logt("ota", "no se pudo abrir la descarga");
        BP32.enableNewBluetoothConnections(true);
        gestoOta();
        return;
    }
    https.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    int code = https.GET();
    int len = https.getSize();
    if (code != HTTP_CODE_OK || len <= 0) {
        logt("ota", "descarga HTTP %d, tamano %d", code, len);
        https.end();
        BP32.enableNewBluetoothConnections(true);
        gestoOta();
        return;
    }

    bool ok = false;
    if (Update.begin(len)) {
        size_t written = Update.writeStream(*https.getStreamPtr());
        ok = (written == (size_t)len) && Update.end();
        if (!ok) logt("ota", "escrito %u/%d (%s)", (unsigned)written, len, Update.errorString());
    } else {
        logt("ota", "Update.begin fallo (%s)", Update.errorString());
    }
    https.end();
    BP32.enableNewBluetoothConnections(true);  // se acabo la descarga: vuelve el escaneo

    gestoOta();  // aviso: termino la actualizacion
    if (ok) {
        logt("ota", "OK, reiniciando");
        delay(200);
        ESP.restart();
    }
}

// ----------------------------------- control por WiFi + OTA manual por HTTP
static bool validOrder(int o) {
    switch (o) {
        case O_STOP: case O_FWD: case O_BACK: case O_LEFT: case O_RIGHT:
        case O_UPLEFT: case O_DOWNLEFT: case O_UPRIGHT: case O_DOWNRIGHT:
        case O_CCW: case O_CW:
        case O_M1: case O_M2: case O_M3: case O_M4:
        case O_SVL: case O_SVR: case O_SVC:
            return true;
        default:
            return false;
    }
}

// Sonar: el UNO manda "D:<cm> Vn" por la misma UART de las ordenes (solo en manual).
static int g_distCm = -1;
static char g_unoVer[8] = "";          // marcador de version del sketch del UNO ("V2")
static int g_line[3] = {-1, -1, -1};   // sensores de linea A0/A1/A2 del UNO
static int g_batMv = 0;                // tension del pack en mV (0 = sin lectura)
static int g_batMa = 0;                // corriente en mA (negativa = cargando)
static int g_modo = 0;

// --- registro: anillo en RAM RTC (sobrevive a los reinicios) + anillo en RAM (la
// sesion entera) + cola hacia un sink TCP en el puerto 83. Todo lo que entra por
// logt()/logf() queda en los tres sitios y ademas sale por el UART0 si hay cable.
// Asi se puede seguir el robot en una prueba real sin conectarle nada.
#include <stdarg.h>
#define LOG_SZ 4096          // anillo RTC: la RAM lenta son 8 KB y la comparte la radio
#define LOGRAM_SZ 8192       // anillo RAM: ultimos ~1 min (heap del robot ronda 27 KB)
#define LOGQ_SZ 2048         // cola del sink TCP (si el lector no da abasto, se descarta)
#define LOG_MAGIC 0x5A434C47u

RTC_NOINIT_ATTR static char g_log[LOG_SZ];
RTC_NOINIT_ATTR static uint32_t g_logMagic, g_logHead, g_logLen;
RTC_NOINIT_ATTR static uint32_t g_bootN;   // arranques desde el ultimo corte de bateria

// Los dos anillos grandes van en el heap: en .bss no caben (dram0_0_seg va justo
// y el enlazador se pasa). logBufsInit() se llama al principio de setup().
static char* g_logRam = nullptr;
static uint32_t g_logRamHead, g_logRamLen;
static char* g_logQ = nullptr;
static uint32_t g_logQHead, g_logQLen;
static uint16_t g_logQDrop;
static volatile bool g_logCliOn = false;   // hay alguien escuchando en el 83
static portMUX_TYPE g_logMux = portMUX_INITIALIZER_UNLOCKED;

// En PSRAM siempre: en la RAM interna dejan al robot con ~19 KB y el handshake TLS
// de mbedTLS se queda sin memoria (err=-32512). Aqui sobran 4 MB.
static char* logAlloc(uint32_t n) {
    char* p = (char*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = (char*)heap_caps_malloc(n, MALLOC_CAP_8BIT);
    return p;
}

static void logBufsInit() {
    if (!g_logRam) g_logRam = logAlloc(LOGRAM_SZ);
    if (!g_logQ) g_logQ = logAlloc(LOGQ_SZ);
}

static void logRingPush(char* buf, uint32_t sz, uint32_t* head, uint32_t* len, const char* s, int n) {
    for (int i = 0; i < n; i++) {
        buf[*head] = s[i];
        *head = (*head + 1) % sz;
        if (*len < sz) (*len)++;
    }
}

static void logRaw(const char* s, int n) {
    if (n <= 0) return;
    portENTER_CRITICAL(&g_logMux);
    if (g_logMagic != LOG_MAGIC) {
        g_logMagic = LOG_MAGIC;
        g_logHead = g_logLen = 0;
        g_logRamHead = g_logRamLen = 0;
        g_logQHead = g_logQLen = 0;
        g_logQDrop = 0;
        g_bootN = 0;
    }
    logRingPush(g_log, LOG_SZ, &g_logHead, &g_logLen, s, n);
    if (g_logRam) logRingPush(g_logRam, LOGRAM_SZ, &g_logRamHead, &g_logRamLen, s, n);
    if (g_logCliOn && g_logQ) {          // sin lector no se gasta ni un ciclo
        if (g_logQLen + (uint32_t)n <= LOGQ_SZ) {
            for (int i = 0; i < n; i++) {
                g_logQ[g_logQHead] = s[i];
                g_logQHead = (g_logQHead + 1) % LOGQ_SZ;
            }
            g_logQLen += n;
        } else {
            g_logQDrop++;
        }
    }
    portEXIT_CRITICAL(&g_logMux);
    if (!g_unoBusy) Serial.write((const uint8_t*)s, n);   // y tambien por el puerto serie
}

// Formato: "[12.345]tag: mensaje" — el tiempo es el uptime, que es lo unico que
// hay (sin NTP). Sirve para medir latencias y ver donde se cuelga.
static void vlog(char lvl, const char* tag, const char* fmt, va_list ap) {
    char msg[192];
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    if (n < 0) return;
    if (n > (int)sizeof(msg) - 1) n = sizeof(msg) - 1;
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) n--;
    unsigned long ms = millis();
    char line[256];
    int m = snprintf(line, sizeof(line), "[%lu.%03lu]%c%s: %.*s\n",
                     ms / 1000UL, ms % 1000UL, lvl, tag, n, msg);
    if (m <= 0) return;
    logRaw(line, m < (int)sizeof(line) ? m : (int)sizeof(line));
}

static void logt(const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(' ', tag, fmt, ap);
    va_end(ap);
}

static void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(' ', "app", fmt, ap);
    va_end(ap);
}

// ------------------------------------------------ monitor por red (TCP 83)
// La tarea del sink es la unica que escribe en el socket: si el cliente deja de
// leer, se bloquea ella y no el loop(), que es lo que mueve el robot.
static WiFiServer logSrv(83);
static bool g_logTaskOn = false;

static size_t logQPop(char* dst, size_t max) {
    size_t k = 0;
    portENTER_CRITICAL(&g_logMux);
    while (k < max && g_logQLen) {
        dst[k++] = g_logQ[(g_logQHead + LOGQ_SZ - g_logQLen) % LOGQ_SZ];
        g_logQLen--;
    }
    portEXIT_CRITICAL(&g_logMux);
    return k;
}

static void logTask(void*) {
    char buf[512], pre[1600];
    for (;;) {
        if (!logSrv.hasClient()) {
            g_logCliOn = false;
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        WiFiClient c = logSrv.accept();
        if (!c) { vTaskDelay(pdMS_TO_TICKS(250)); continue; }
        c.setNoDelay(true);
        // descartar lo que quedara de una conexion anterior (el historial va abajo)
        portENTER_CRITICAL(&g_logMux);
        g_logQHead = g_logQLen = 0;
        portEXIT_CRITICAL(&g_logMux);
        // contexto: lo ultimo que ya estaba en el anillo antes de conectar
        uint32_t n = 0;
        portENTER_CRITICAL(&g_logMux);
        if (g_logRam) {
            n = g_logRamLen < sizeof(pre) ? g_logRamLen : sizeof(pre);
            for (uint32_t i = 0; i < n; i++)
                pre[i] = g_logRam[(g_logRamHead + LOGRAM_SZ - n + i) % LOGRAM_SZ];
        }
        portEXIT_CRITICAL(&g_logMux);
        c.printf("\n== monitor v%s uptime %lus (historial de %u B) ==\n",
                 FW_VERSION, millis() / 1000, (unsigned)n);
        if (n) c.write((const uint8_t*)pre, n);
        g_logCliOn = true;
        while (c.connected()) {
            size_t k = logQPop(buf, sizeof(buf));
            if (k) {
                if (c.write((const uint8_t*)buf, k) != k) break;
            } else {
                vTaskDelay(pdMS_TO_TICKS(40));
            }
        }
        g_logCliOn = false;
        c.stop();
    }
}

static void logNetBegin() {
    logSrv.begin();
    logSrv.setNoDelay(true);
    if (g_logTaskOn) return;
    g_logTaskOn = true;
    xTaskCreatePinnedToCore(logTask, "logtcp", 4096, nullptr, 1, nullptr, 0);
}

static const char* resetNombre(int r) {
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
        default: return "?";
    }
}                 // 0 manual, 1 obstaculos, 2 seguir, 3 linea
                                       // (lo recuerda el ESP32: el UNO no lo reporta)
static void sonarRead() {
    static String line;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n') {
            if (line.startsWith("D:")) {
                const char* s = line.c_str() + 2;
                g_distCm = atoi(s);
                const char* sp = strchr(s, ' ');
                if (sp) {
                    strncpy(g_unoVer, sp + 1, sizeof(g_unoVer) - 1);
                    g_unoVer[sizeof(g_unoVer) - 1] = 0;
                }
            } else if (line.startsWith("L:")) {
                int a, b, d;
                if (sscanf(line.c_str() + 2, "%d,%d,%d", &a, &b, &d) == 3) {
                    g_line[0] = a; g_line[1] = b; g_line[2] = d;
                }
            } else if (line.startsWith("B:")) {   // INA219 del UNO (v1.42)
                int mv, ma;
                if (sscanf(line.c_str() + 2, "%d,%d", &mv, &ma) == 2) {
                    g_batMv = mv; g_batMa = ma;
                }
            }
            // traza del enlace con el UNO: como mucho una linea por segundo, para
            // que el anillo no se llene con el sonar a 10 Hz
            static unsigned long lastTrace = 0;
            if (line.length() && millis() - lastTrace > 1000) {
                lastTrace = millis();
                logt("uno", "<- %s", line.c_str());
            }
            line = "";
        } else if (c != '\r' && line.length() < 24) {
            line += c;
        }
    }
}

static void handleDist() {
    uiServer.send(200, "text/plain", String(g_distCm));
}

// 43,512,610,498: distancia en cm y las tres lecturas de linea (A0,A1,A2)
static void handleSens() {
    char buf[48];
    snprintf(buf, sizeof(buf), "%d,%d,%d,%d,%d,%d", g_distCm, g_line[0], g_line[1], g_line[2], g_batMv, g_batMa);
    uiServer.send(200, "text/plain", buf);
}

// Aplica una orden del cliente. La usan /c?o= y el WebSocket: el comportamiento
// tiene que ser identico por los dos caminos.
static void aplicarOrden(int o) {
    if (o >= O_M1 && o <= O_M4) {
        // Orden de modo: se manda UNA vez y el keepalive vuelve a O_STOP. Si se
        // reenviara cada 200 ms el UNO reentraria en el modo y no maniobraria.
        g_modo = o - O_M1;
        unoOrder((uint8_t)o);
        g_order = O_STOP;
        return;
    }
    g_remoteMs = millis();
    unoOrder((uint8_t)o);
}

static void handleCtrl() {
    if (!uiServer.hasArg("o")) { uiServer.send(400, "text/plain", "falta o"); return; }
    int o = uiServer.arg("o").toInt();
    if (!validOrder(o)) { uiServer.send(400, "text/plain", "orden invalida"); return; }
    aplicarOrden(o);
    uiServer.send(200, "text/plain", "ok");
}

// ------------------------------------------------ WebSocket de control (82)
// Una conexion persistente en vez de una peticion HTTP por orden: el WebServer
// atiende de una en una y el keepalive de la pagina (cada 250 ms) lo saturaba
// hasta colgar el ESP32. Aqui el cliente manda "o=<orden>" y el robot empuja
// "s=<dist>,<L>,<C>,<R>" cada 300 ms por la misma conexion, sin polling.
// RFC 6455 minimo hecho a mano: no entra ninguna libreria nueva.
// Sin watchdog a proposito: un reinicio a media OTA dejaria el UNO a medias, y
// el estado se recupera cerrando y reabriendo la conexion.
static WiFiServer wsServer(82);
static WiFiClient wsCli;
static uint8_t wsEstado = 0;      // 0 sin cliente, 1 handshake, 2 abierto
static String wsReq;              // peticion HTTP del handshake
static unsigned long wsT0 = 0;
static uint8_t wsIn[192];         // una trama entrante (solo llegan ordenes)
static size_t wsInLen = 0;
static unsigned long wsLastPush = 0;

static void wsCerrar() {
    if (wsCli) wsCli.stop();
    wsEstado = 0;
    wsReq = "";
    wsInLen = 0;
}

static void wsEnviar(uint8_t op, const char* txt) {
    size_t n = strlen(txt);
    if (!wsCli.connected() || n > 125) return;
    uint8_t h[2] = {(uint8_t)(0x80 | op), (uint8_t)n};
    wsCli.write(h, 2);
    wsCli.write((const uint8_t*)txt, n);
}

// Valor de una cabecera HTTP (el nombre no distingue mayusculas).
static String wsCabecera(const String& req, const char* nombre) {
    size_t nl = strlen(nombre);
    int i = 0, len = (int)req.length();
    while (i < len) {
        int e = req.indexOf('\n', i);
        if (e < 0) e = len;
        if (e - i > (int)nl && req[i + nl] == ':' && !strncasecmp(req.c_str() + i, nombre, nl)) {
            String v = req.substring(i + nl + 1, e);
            v.trim();
            return v;
        }
        i = e + 1;
    }
    return String();
}

// 101 con Sec-WebSocket-Accept = base64(sha1(key + GUID del RFC 6455)).
static void wsAceptar(const String& key) {
    String src = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    static mbedtls_sha1_context ctx;
    unsigned char sha[20], b64[40];
    size_t olen = 0;
    mbedtls_sha1_init(&ctx);
    mbedtls_sha1_starts(&ctx);
    mbedtls_sha1_update(&ctx, (const unsigned char*)src.c_str(), src.length());
    mbedtls_sha1_finish(&ctx, sha);
    if (mbedtls_base64_encode(b64, sizeof(b64), &olen, sha, sizeof(sha)) != 0) { wsCerrar(); return; }
    String r = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
               "Connection: Upgrade\r\nSec-WebSocket-Accept: ";
    r += String((const char*)b64, olen);
    r += "\r\n\r\n";
    wsCli.write((const uint8_t*)r.c_str(), r.length());
}

// "o=<orden>" -> mismo camino que /c?o=
static void wsOrden(const char* t) {
    int o = -1;
    if (strncmp(t, "o=", 2) == 0) o = atoi(t + 2);
    if (o < 0 || !validOrder(o)) { wsEnviar(1, "err"); return; }
    aplicarOrden(o);
    wsEnviar(1, "ok");
}

// Consume una trama completa del buffer. Devuelve los bytes usados (0 = aun
// falta trozo). El cliente siempre enmascara: si no, se cierra.
static size_t wsTrama() {
    size_t n = wsInLen;
    if (n < 2) return 0;
    if (!(wsIn[1] & 0x80)) { wsCerrar(); return n; }
    uint8_t op = wsIn[0] & 0x0F;
    size_t len = wsIn[1] & 0x7F, i = 2;
    if (len == 126) {
        if (n < 4) return 0;
        len = ((size_t)wsIn[2] << 8) | wsIn[3];
        i = 4;
    } else if (len == 127 || len > sizeof(wsIn) - 6) {
        wsCerrar();      // 64 bits: ni el WebView ni el APK lo mandan
        return n;
    }
    if (n < i + 4 + len) return 0;
    char t[64];
    size_t k = 0;
    for (size_t j = 0; j < len && k < sizeof(t) - 1; j++)
        t[k++] = (char)(wsIn[i + 4 + j] ^ wsIn[i + (j & 3)]);
    t[k] = 0;
    if (op == 8) { wsEnviar(8, ""); wsCerrar(); return n; }
    if (op == 1) wsOrden(t);
    return i + 4 + len;
}

// Una vuelta del servidor: sin esperas, si no hay nada que hacer no toca el aire.
static void wsPoll() {
    if (wsEstado == 0) {
        if (!wsServer.hasClient()) return;
        wsCli = wsServer.accept();
        if (!wsCli) return;
        wsCli.setTimeout(20);    // una escritura a un cliente que no lee no congela el loop
        wsEstado = 1;
        wsReq = "";
        wsInLen = 0;
        wsT0 = millis();
        return;
    }
    if (wsEstado == 1) {         // handshake repartido entre varias vueltas
        // el handshake del WebView ronda los 500 B (User-Agent incluido): 1200
        // deja sitio de sobra sin que un cliente pesado se lleve la memoria
        while (wsCli.available() && wsReq.length() < 1200) {
            wsReq += (char)wsCli.read();
            if (wsReq.endsWith("\r\n\r\n")) break;
        }
        if (wsReq.endsWith("\r\n\r\n")) {
            String key = wsCabecera(wsReq, "sec-websocket-key");
            wsReq = "";
            if (key.length() != 24) { wsCerrar(); return; }
            wsAceptar(key);
            wsEstado = 2;
            wsLastPush = 0;
        } else if (!wsCli.connected() || millis() - wsT0 > 3000) {
            wsCerrar();
        }
        return;
    }
    // abierto: un solo cliente; si llega otro se descarta para no llenar la cola
    if (wsServer.hasClient()) wsServer.accept().stop();
    if (!wsCli.connected()) { wsCerrar(); return; }
    while (wsCli.available() && wsInLen < sizeof(wsIn)) wsIn[wsInLen++] = (uint8_t)wsCli.read();
    size_t usado;
    while (wsEstado == 2 && (usado = wsTrama()) > 0) {
        // v1.44: wsTrama() llama a wsCerrar() (que pone wsInLen=0) y aun asi
        // devuelve los bytes que habia; restarlos dejaba wsInLen bajo cero y el
        // memmove se llevaba por delante el chip (panic al cerrar la pagina).
        if (usado > wsInLen) { wsInLen = 0; break; }
        wsInLen -= usado;
        memmove(wsIn, wsIn + usado, wsInLen);
    }
    if (wsEstado != 2) return;
    if (millis() - wsLastPush >= 300) {
        char b[48];
        snprintf(b, sizeof(b), "s=%d,%d,%d,%d,%d,%d", g_distCm, g_line[0], g_line[1], g_line[2], g_batMv, g_batMa);
        wsEnviar(1, b);
        wsLastPush = millis();
    }
}

// GET /rst?ms=5000 -> mantiene el RESET del UNO en bajo (comprobar el cable con
// el polimetro). Sin argumento, 5 s.
static void handleRst() {
    int ms = uiServer.hasArg("ms") ? uiServer.arg("ms").toInt() : 5000;
    if (ms < 100 || ms > 20000) ms = 5000;
    pinMode(UNO_RST_PIN, OUTPUT);
    digitalWrite(UNO_RST_PIN, LOW);
    uiServer.send(200, "text/plain", "reset del UNO en bajo " + String(ms) + " ms");
    delay(ms);
    pinMode(UNO_RST_PIN, INPUT);
}

// GET /info -> red, IP y senal: para saber a que red se engancha el robot
static void handleInfo() {
    uiServer.send(200, "text/plain",
                  WiFi.SSID() + " " + WiFi.localIP().toString() + " " + String(WiFi.RSSI()) + " dBm");
}

// GET /capture -> una foto JPEG suelta (el stream manda MJPEG continuo)
static void handleCapture() {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) { uiServer.send(500, "text/plain", "sin frame"); return; }
    uint8_t* jpg = nullptr;
    size_t len = 0;
    bool ok = frame2jpg(fb, 12, &jpg, &len);   // q12: mas detalle que el stream (q16)
    esp_camera_fb_return(fb);
    if (!ok) { uiServer.send(500, "text/plain", "no convierte"); return; }
    uiServer.setContentLength(len);
    uiServer.send(200, "image/jpeg", "");
    uiServer.sendContent((const char*)jpg, len);
    free(jpg);
}

// GET /control?v=<ajuste>&x=<valor> -> ajustes del sensor (los mismos del ejemplo
// CameraWebServer de Arduino, que es lo que trae el firmware del fabricante).
static void handleControl() {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) { uiServer.send(500, "text/plain", "sin camara"); return; }
    String v = uiServer.arg("v");
    int x = uiServer.arg("x").toInt();
    int rc = -1;
    if (v == "framesize")       rc = s->set_framesize(s, (framesize_t)x);
    else if (v == "quality")    rc = s->set_quality(s, x);
    else if (v == "brightness") rc = s->set_brightness(s, x);
    else if (v == "contrast")   rc = s->set_contrast(s, x);
    else if (v == "saturation") rc = s->set_saturation(s, x);
    else if (v == "hmirror")    rc = s->set_hmirror(s, x);
    else if (v == "vflip")      rc = s->set_vflip(s, x);
    else if (v == "whitebal")   rc = s->set_whitebal(s, x);
    else if (v == "awb_gain")   rc = s->set_awb_gain(s, x);
    else if (v == "aec")        rc = s->set_exposure_ctrl(s, x);
    else if (v == "aec_value")  rc = s->set_aec_value(s, x);
    else if (v == "gain")       rc = s->set_gain_ctrl(s, x);
    else if (v == "agc_gain")   rc = s->set_agc_gain(s, x);
    uiServer.send(200, "text/plain", v + "=" + String(x) + (rc == 0 ? " ok" : " err"));
}

// GET /status -> los ajustes actuales, para que la pagina ponga los deslizadores
// donde toca al abrirse.
static void handleStatus() {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) { uiServer.send(500, "text/plain", "sin camara"); return; }
    String j = "{";
    j += "\"modo\":" + String(g_modo);
    j += ",\"framesize\":" + String(s->status.framesize);
    j += ",\"quality\":" + String(s->status.quality);
    j += ",\"brightness\":" + String(s->status.brightness);
    j += ",\"contrast\":" + String(s->status.contrast);
    j += ",\"saturation\":" + String(s->status.saturation);
    j += ",\"hmirror\":" + String(s->status.hmirror);
    j += ",\"vflip\":" + String(s->status.vflip);
    j += ",\"whitebal\":" + String(s->status.awb);
    j += ",\"awb_gain\":" + String(s->status.awb_gain);
    j += ",\"aec\":" + String(s->status.aec);
    j += ",\"aec_value\":" + String(s->status.aec_value);
    j += ",\"gain\":" + String(s->status.agc);
    j += ",\"agc_gain\":" + String(s->status.agc_gain);
    j += "}";
    uiServer.send(200, "application/json", j);
}

// GET /log -> registro guardado en memoria RTC (sobrevive a los reinicios)
static void handleLog() {
    static char buf[LOG_SZ];                 // 6 KB en BSS: no cabe en la pila
    String out;
    if (uiServer.hasArg("prev")) {           // copia guardada en NVS tras un crash
        Preferences p;
        if (p.begin("crashlog", true)) {
            uint32_t len = p.getUInt("len", 0), head = p.getUInt("head", 0);
            if (p.getBytes("prev", buf, LOG_SZ) == LOG_SZ) {
                if (len > LOG_SZ) len = LOG_SZ;
                out.reserve(len + 1);
                for (uint32_t i = 0; i < len; i++) out += buf[(head + LOG_SZ - len + i) % LOG_SZ];
            }
            p.end();
        }
        uiServer.send(200, "text/plain", out.length() ? out : String("(sin copia de crash)"));
        return;
    }
    out.reserve(g_logLen + 1);
    for (uint32_t i = 0; i < g_logLen; i++)
        out += g_log[(g_logHead + LOG_SZ - g_logLen + i) % LOG_SZ];
    uiServer.send(200, "text/plain", out);
}

// GET /logs[?n=200] -> anillo en RAM: la sesion completa, con horas de uptime.
// (/log es el anillo RTC: corto pero sobrevive a los reinicios y a un crash.)
static void handleLogs() {
    char buf[512];
    uint32_t len, head;
    if (!g_logRam) { uiServer.send(500, "text/plain", "sin buffer de log"); return; }
    portENTER_CRITICAL(&g_logMux);
    len = g_logRamLen;
    head = g_logRamHead;
    portEXIT_CRITICAL(&g_logMux);
    if (uiServer.hasArg("n")) {              // solo la cola, para mirar al vuelo
        long k = uiServer.arg("n").toInt();
        if (k > 0 && (uint32_t)k < len) len = k;
    }
    uiServer.sendHeader("Cache-Control", "no-store");
    uiServer.setContentLength(len);
    uiServer.send(200, "text/plain; charset=utf-8", "");
    uint32_t start = (head + LOGRAM_SZ - len) % LOGRAM_SZ;
    for (uint32_t i = 0; i < len;) {
        uint32_t take = len - i;
        if (take > sizeof(buf)) take = sizeof(buf);
        if (start + take > LOGRAM_SZ) take = LOGRAM_SZ - start;   // sin cruzar el final
        portENTER_CRITICAL(&g_logMux);
        memcpy(buf, g_logRam + start, take);
        portEXIT_CRITICAL(&g_logMux);
        uiServer.sendContent(buf, take);
        start = (start + take) % LOGRAM_SZ;
        i += take;
    }
}

// GET /diag -> contadores en JSON: para ver de un golpe si el robot esta vivo,
// si el UNO contesta y si se perdieron lineas del log.
static void handleDiag() {
    char b[512];
    // int_max / psram: el TLS de mbedTLS necesita un bloque contiguo de 16 KB si
    // MBEDTLS_EXTERNAL_MEM_ALLOC no esta activo. Sin estos dos numeros no se
    // puede saber desde fuera si el OTA va a fallar por fragmentacion.
    snprintf(b, sizeof(b),
             "{\"fw\":\"%s\",\"uptime_s\":%lu,\"arranques\":%lu,\"heap\":%u,\"heap_min\":%u,"
             "\"int_max\":%u,\"psram\":%u,\"largest\":%u,"
             "\"loop_max_us\":%lu,\"wifi\":%d,\"rssi\":%d,\"ssid\":\"%s\",\"ip\":\"%s\","
             "\"ordenes\":%lu,\"uno_tx\":%lu,\"wifi_enlaces\":%lu,\"log_drop\":%u,"
             "\"log_ram\":%lu,\"uno_ver\":\"%s\",\"dist_cm\":%d}",
             FW_VERSION, millis() / 1000, (unsigned long)g_bootN,
             (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
             (unsigned)ESP.getFreePsram(), (unsigned)ESP.getMaxAllocHeap(),
             (unsigned long)g_loopMaxUs, (int)WiFi.status(), WiFi.RSSI(),
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
             (unsigned long)g_orders, (unsigned long)g_unoTx,
             (unsigned long)g_wifiReconn, (unsigned)g_logQDrop,
             (unsigned long)g_logRamLen, g_unoVer, g_distCm);
    uiServer.send(200, "application/json", b);
}

// GET /checkupdate -> consulta el release y actualiza al momento (boton ACT.)
static void handleCheckupdate() {
    Release r;
    if (!releaseFetch(r)) { uiServer.send(200, "text/plain", "sin datos del release"); return; }
    if (versionNum(r.tag) <= versionNum(FW_VERSION)) {
        uiServer.send(200, "text/plain", "al dia (" + r.tag + ")");
        return;
    }
    uiServer.send(200, "text/plain", "actualizando a " + r.tag + "...");
    uiServer.client().flush();
    delay(300);
    otaDesdeRelease();
}

static void handleRoot() {
    String html = FPSTR(PAGE_HTML);
    html.replace("%V%", FW_VERSION);  // la pagina muestra v1.4, v1.5, ...
    uiServer.send(200, "text/html", html);
}

// Iluminacion: /ledon y /ledoff (GET). Los mismos nombres que ya usaba robot.py.
static void handleLed() {
    bool on = uiServer.uri() == "/ledon";
    digitalWrite(LED_PIN, on ? HIGH : LOW);
    uiServer.send(200, "text/plain", "ok");
}

// Reposo: /sleep?m=N para los motores y duerme el ESP32 N minutos (1..180, 10 por
// defecto). Al agotarse el temporizador reinicia solo: WiFi, camara y OTA ya van en
// setup(). Mientras duerme no responde: el deep sleep apaga la radio.
static void handleSleep() {
    int m = uiServer.hasArg("m") ? uiServer.arg("m").toInt() : 10;
    if (m < 1) m = 1;
    if (m > 180) m = 180;
    unoOrder(O_M1);     // en automatico el UNO conduce solo: primero a manual
    delay(50);
    unoOrder(O_STOP);   // y ahora si, parado
    delay(50);
    unoSend(O_STOP);
    logf("reposo %d min: M1+STOP enviados\n", m);
    // v1.31: en modo automatico el UNO solo lee la UART dentro de sus delays, asi
    // que un unico par de paquetes se pierde. Tres rondas espaciadas.
    for (int i = 0; i < 3; i++) {
        delay(250);
        unoSend(O_M1);
        delay(50);
        unoSend(O_STOP);
    }
    delay(100);
    digitalWrite(LED_PIN, LOW);
    char msg[24];
    snprintf(msg, sizeof(msg), "durmiendo %d min", m);
    uiServer.send(200, "text/plain", msg);
    uiServer.client().flush();
    delay(300);         // que salga la respuesta antes de apagar
    esp_sleep_enable_timer_wakeup((uint64_t)m * 60ULL * 1000000ULL);
    esp_deep_sleep_start();
}

// Programar el UNO por WiFi (Fase 3): para entrar a su bootloader hay que pulsar su
// RESET, y el escudo puede o no llevar esa linea. Solo el bootloader (optiboot)
// contesta al sync STK500 con 0x14 0x10, asi que probar los GPIO libres es concluyente.
static const uint8_t RST_CAND[] = {12, 13, 14, 15, 2};

static bool bootloaderSync(uint8_t pin, int* ms) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    delay(50);                                  // pulso de RESET
    pinMode(pin, INPUT);                        // se suelta: el pull-up del UNO lo sube
    while (Serial.available()) Serial.read();   // tira lo que quede en la linea
    Serial.write(0x30); Serial.write(0x20);     // STK_GET_SYNC
    Serial.flush();
    unsigned long t0 = millis();
    int st = 0;
    while (millis() - t0 < 600) {
        if (!Serial.available()) { delay(1); continue; }
        uint8_t b = Serial.read();
        if (b == 0x14) st = 1;                  // INSYNC
        else if (st == 1 && b == 0x10) { *ms = (int)(millis() - t0); return true; }
        else st = 0;
    }
    return false;
}

// GET /unoprobe -> que GPIO (si alguno) resetea el UNO
// ------------------------------------------ OTA del UNO (STK500v1 por UART0)
// El sketch del UNO lleva la orden 254: imprime "254", se resetea por watchdog y
// su bootloader (optiboot) escucha ~1 s. Aqui se le habla como avrdude: sync,
// load address y prog page de 128 B. Nada de cables: el enlace serie ya existe.
static int stkRead(uint8_t* buf, int n, unsigned ms) {
    unsigned long t0 = millis();
    int got = 0;
    while (got < n && millis() - t0 < ms) {
        if (Serial.available()) buf[got++] = (uint8_t)Serial.read();
        else delay(1);
    }
    return got;
}

// respuesta esperada de optiboot: INSYNC (0x14) + OK (0x10)
static bool stkCmd(const uint8_t* cmd, int len) {
    Serial.write(cmd, len);
    Serial.flush();
    uint8_t r[2];
    if (stkRead(r, 2, 400) != 2) return false;
    return r[0] == 0x14 && r[1] == 0x10;
}

// Bytes que llegan del UNO mientras se busca el bootloader (para el mensaje de error)
static int g_unoRx = 0;

static bool unoEntrarBootloader() {
    g_unoBusy = true;
    g_unoRx = 0;
    // Misma secuencia que /unoprobe, que es la que entra de verdad: parar el
    // keepalive, dejar que el UNO se calle y solo entonces pulsar el RESET.
    // Pulsando en frio (como hacia antes) optiboot no contesta nunca.
    unoOrder(O_STOP);
    delay(50);
    unoSend(O_STOP);
    while (Serial.available()) Serial.read();
    unsigned long t0 = millis();
    while (millis() - t0 < 500) {
        if (Serial.available()) Serial.read();
        else delay(1);
    }
    int ms = 0;
    bool ok = bootloaderSync(UNO_RST_PIN, &ms);
    if (!ok) {  // por si el cable acabo en otro GPIO: la serigrafia del cabezal enganya
        for (unsigned i = 0; i < sizeof(RST_CAND); i++) {
            if (RST_CAND[i] == UNO_RST_PIN) continue;
            if (bootloaderSync(RST_CAND[i], &ms)) { ok = true; break; }
        }
    }
    if (!ok) { g_unoBusy = false; return false; }
    delay(20);
    while (Serial.available()) Serial.read();       // el 0x10 (OK) que sigue al INSYNC
    const uint8_t prog[2] = {0x50, 0x20};          // enter progmode
    return stkCmd(prog, 2);
}

static unsigned g_unoFallo = 0;   // ultima pagina intentada (para el mensaje de error)

static bool unoPagina(unsigned addr, const uint8_t* data) {
    g_unoFallo = addr;
    uint8_t cmd[4] = {0x55, (uint8_t)((addr >> 1) & 0xFF), (uint8_t)((addr >> 9) & 0xFF), 0x20};
    if (!stkCmd(cmd, 4)) return false;
    const uint8_t hdr[3] = {0x64, 0x00, 0x80};     // prog page 128 B: DOS bytes de longitud (STK500v1)
    Serial.write(hdr, 3);
    Serial.write((uint8_t)'F');
    Serial.write(data, 128);
    Serial.write((uint8_t)0x20);
    Serial.flush();
    uint8_t r[2];
    if (stkRead(r, 2, 2000) != 2) return false;
    return r[0] == 0x14 && r[1] == 0x10;
}

static int hexNib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Parsea el .hex de Arduino (Intel HEX) y graba pagina a pagina, sin buffer grande.
static bool unoProgramarHex(const String& hex) {
    uint8_t page[128];
    int fill = 0;
    unsigned pageAddr = 0;
    bool eof = false;
    const char* p = hex.c_str();
    size_t i = 0, n = hex.length();
    while (!eof && i + 10 < n) {
        if (p[i] != ':') { i++; continue; }
        int len = hexNib(p[i + 1]) * 16 + hexNib(p[i + 2]);
        unsigned addr = (hexNib(p[i + 3]) << 12) | (hexNib(p[i + 4]) << 8) |
                        (hexNib(p[i + 5]) << 4) | hexNib(p[i + 6]);
        int type = hexNib(p[i + 7]) * 16 + hexNib(p[i + 8]);
        i += 9;
        if (type == 1) { eof = true; break; }      // fin de fichero
        if (type != 0) { i += len * 2 + 2; continue; }
        for (int k = 0; k < len; k++, i += 2) {
            if (fill == 0) pageAddr = addr - (addr % 128);
            page[fill++] = (uint8_t)(hexNib(p[i]) * 16 + hexNib(p[i + 1]));
            if (fill == 128) {
                if (!unoPagina(pageAddr, page)) return false;
                fill = 0;
            }
        }
        i += 2;                                    // checksum
    }
    if (fill) {                                    // ultima pagina incompleta
        memset(page + fill, 0xFF, 128 - fill);
        if (!unoPagina(pageAddr, page)) return false;
    }
    return eof;
}

static String g_unoHex;

static void unoOtaUpload() {
    HTTPUpload& up = uiServer.upload();
    if (up.status == UPLOAD_FILE_START) {
        g_unoHex = "";
        g_unoHex.reserve(24000);                   // el .hex ronda los 18 KB
    } else if (up.status == UPLOAD_FILE_WRITE) {
        g_unoHex.concat((const char*)up.buf, up.currentSize);
    }
}

static void unoOtaDone() {
    if (!g_unoHex.length()) { uiServer.send(400, "text/plain", "sin fichero"); return; }
    String res = "no entra al bootloader (rx=" + String(g_unoRx) + ")";
    if (unoEntrarBootloader()) {
        res = "FALLO al programar (pagina 0x" + String(g_unoFallo, HEX) + ")";
        if (unoProgramarHex(g_unoHex)) {
            const uint8_t leave[2] = {0x51, 0x20};  // leave progmode: arranca el sketch nuevo
            res = stkCmd(leave, 2) ? "OK" : "programado, pero no arranca";
        }
    }
    g_unoBusy = false;
    g_unoHex = "";
    uiServer.send(200, "text/plain", res);
}

// Actualiza el UNO desde el release: compara la version que el UNO reporta por
// serie (" Vn") con la del asset uno.txt y, si no coinciden, le manda uno.hex.
// Si el UNO no habla no se toca nada: no se puede programar lo que no responde.
static bool unoDesdeRelease() {
    for (int i = 0; i < 60 && !g_unoVer[0]; i++) { sonarRead(); delay(20); }
    if (!g_unoVer[0]) { logt("unoprog", "no reporta version, no se toca"); return false; }

    BP32.enableNewBluetoothConnections(false);
    Release rel;
    if (!releaseFetch(rel) || rel.unoHexUrl.isEmpty() || rel.unoVerUrl.isEmpty()) {
        logt("unoprog", "release %s sin %s/%s", rel.tag.c_str(), UNO_ASSET_HEX, UNO_ASSET_VER);
        BP32.enableNewBluetoothConnections(true);
        return false;
    }

    String ver;
    if (!githubGet(rel.unoVerUrl, ver)) { BP32.enableNewBluetoothConnections(true); return false; }
    ver.trim();
    if (ver == g_unoVer) {
        logt("unoprog", "al dia (%s)", g_unoVer);
        BP32.enableNewBluetoothConnections(true);
        return false;
    }

    String hex;
    if (!githubGet(rel.unoHexUrl, hex)) {
        logt("unoprog", "no se pudo bajar el .hex");
        BP32.enableNewBluetoothConnections(true);
        return false;
    }
    logt("unoprog", "actualizando %s -> %s (%u bytes)", g_unoVer, ver.c_str(), (unsigned)hex.length());
    BP32.enableNewBluetoothConnections(true);   // el .hex ya esta en RAM: vuelve el escaneo

    gestoOta();
    bool ok = false;
    if (unoEntrarBootloader()) {
        ok = unoProgramarHex(hex);
        if (ok) {
            const uint8_t leave[2] = {0x51, 0x20};
            ok = stkCmd(leave, 2);
        }
    }
    g_unoBusy = false;
    gestoOta();
    logt("unoprog", ok ? "OK" : "fallo al programar");
    return ok;
}

static void handleUnoUpdate() {
    uiServer.send(200, "text/plain", "comprobando el release (tarda ~1 min)...");
    unoDesdeRelease();
}

static void handleUnoProbe() {
    unoOrder(O_STOP);   // el UNO va a reiniciarse: que no quede marcha puesta
    delay(50);
    unoSend(O_STOP);
    // El UNO imprime "order" por cada paquete que recibe y nosotros mandamos uno
    // cada 200 ms: si aqui no llega nada, el ESP32 no esta oyendo al UNO y el
    // resultado de abajo no seria fiable.
    while (Serial.available()) Serial.read();
    unsigned long t0 = millis();
    unsigned rx = 0;
    while (millis() - t0 < 500) {
        if (Serial.available()) { Serial.read(); rx++; } else delay(1);
    }
    String res = "rx del UNO: " + String(rx) + " bytes en 500 ms\n";
    res += "linea RESET del UNO:\n";
    for (unsigned i = 0; i < sizeof(RST_CAND); i++) {
        int ms = 0;
        if (bootloaderSync(RST_CAND[i], &ms)) {
            res += "GPIO" + String(RST_CAND[i]) + " SI (sync en " + String(ms) + " ms)\n";
            uiServer.send(200, "text/plain", res);
            return;
        }
        res += "GPIO" + String(RST_CAND[i]) + " no\n";
    }
    res += "NINGUNA (hace falta un cable GPIO->RESET del UNO)\n";
    uiServer.send(200, "text/plain", res);
}

// Sonda del camino de vuelta UNO->ESP32: el UNO imprime `order` por cada paquete
// valido y el keepalive manda uno cada 200 ms, asi que el GPIO que este conectado
// a su TX vera flancos. Se miran los GPIO libres (16/17 los usa la PSRAM en QUAD).
static volatile unsigned g_edges = 0;
static void IRAM_ATTR cuentaFlanco() { g_edges++; }

static void handleRxScan() {
    String res = "flancos en 400 ms (el UNO habla cada 200 ms):\n";
    for (unsigned i = 0; i < sizeof(RST_CAND); i++) {
        uint8_t p = RST_CAND[i];
        g_edges = 0;
        pinMode(p, INPUT);  // sin pull-up: no cargamos la linea del UNO
        attachInterrupt(digitalPinToInterrupt(p), cuentaFlanco, FALLING);
        unsigned long t0 = millis();
        while (millis() - t0 < 400) delay(1);
        detachInterrupt(digitalPinToInterrupt(p));
        res += "GPIO" + String(p) + ": " + String(g_edges) + " flancos\n";
    }
    res += "GPIO3 (RX del UART0): " + String(Serial.available()) + " bytes en buffer\n";
    uiServer.send(200, "text/plain", res);
}

// Sonda del CONTENIDO: el UNO imprime `order` (30 0D 0A = "0\r\n") por cada paquete
// valido; nosotros mandamos A5 00 5A. Distingue "me oye el UNO" de "me oigo yo mismo".
static volatile unsigned g_e14 = 0, g_e2 = 0;
static void IRAM_ATTR c14() { g_e14++; }
static void IRAM_ATTR c2() { g_e2++; }

static void handleRxBytes() {
    String res = "";
    pinMode(14, INPUT);
    pinMode(2, INPUT);
    attachInterrupt(digitalPinToInterrupt(14), c14, FALLING);
    attachInterrupt(digitalPinToInterrupt(2), c2, FALLING);
    // A) en reposo: el keepalive no corre (este handler bloquea loop()), asi que
    //    cualquier flanco aqui NO lo causan nuestros paquetes.
    g_e14 = 0; g_e2 = 0;
    unsigned long t0 = millis();
    while (millis() - t0 < 400) delay(1);
    res += "reposo 400 ms: GPIO14=" + String(g_e14) + " GPIO2=" + String(g_e2) + "\n";

    // B) un unico paquete al UNO
    while (Serial.available()) Serial.read();
    g_e14 = 0; g_e2 = 0;
    unoOrder(O_STOP);
    delay(10);
    unoSend(O_STOP);
    String hex = "";
    t0 = millis();
    while (millis() - t0 < 400) {
        while (Serial.available()) {
            char b[4];
            snprintf(b, sizeof(b), "%02X ", (uint8_t)Serial.read());
            hex += b;
        }
        delay(1);
    }
    detachInterrupt(digitalPinToInterrupt(14));
    detachInterrupt(digitalPinToInterrupt(2));
    res += "tras 1 paquete (A5 00 5A): GPIO14=" + String(g_e14) + " GPIO2=" + String(g_e2) + "\n";
    res += "bytes UART0 (hex): " + (hex.length() ? hex : String("(ninguno)")) + "\n";
    uiServer.send(200, "text/plain", res);
}

// OTA manual: el PC sube el binario con `curl -F firmware=@firmware.bin /update`.
static void httpUpdateDone() {
    BP32.enableNewBluetoothConnections(true);   // si falla, que el mando pueda engancharse
    uiServer.send(200, "text/plain", Update.hasError() ? "FAIL" : "OK");
    delay(300);
    ESP.restart();
}

static void httpUpdateUpload() {
    HTTPUpload& up = uiServer.upload();
    if (up.status == UPLOAD_FILE_START) {
        // sin escaneo BT: la radio es la misma y el aire se reparte
        BP32.enableNewBluetoothConnections(false);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) logt("ota", "begin: %s", Update.errorString());
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (Update.write(up.buf, up.currentSize) != up.currentSize) logt("ota", "write: %s", Update.errorString());
    } else if (up.status == UPLOAD_FILE_END) {
        if (!Update.end(true)) logt("ota", "end: %s", Update.errorString());
    }
}

static void httpBegin() {
    uiServer.on("/", HTTP_GET, handleRoot);
    uiServer.on("/c", HTTP_GET, handleCtrl);
    uiServer.on("/dist", HTTP_GET, handleDist);
    uiServer.on("/sens", HTTP_GET, handleSens);
    uiServer.on("/rst", HTTP_GET, handleRst);
    uiServer.on("/ledon", HTTP_GET, handleLed);
    uiServer.on("/ledoff", HTTP_GET, handleLed);
    uiServer.on("/sleep", HTTP_GET, handleSleep);
    uiServer.on("/unoprobe", HTTP_GET, handleUnoProbe);
    uiServer.on("/unoupdate", HTTP_GET, handleUnoUpdate);
    uiServer.on("/info", HTTP_GET, handleInfo);
    uiServer.on("/log", HTTP_GET, handleLog);
    uiServer.on("/logs", HTTP_GET, handleLogs);
    uiServer.on("/diag", HTTP_GET, handleDiag);
    uiServer.on("/checkupdate", HTTP_GET, handleCheckupdate);
    uiServer.on("/capture", HTTP_GET, handleCapture);
    uiServer.on("/control", HTTP_GET, handleControl);
    uiServer.on("/status", HTTP_GET, handleStatus);
    uiServer.on("/rxscan", HTTP_GET, handleRxScan);
    uiServer.on("/rxbytes", HTTP_GET, handleRxBytes);
    uiServer.on("/updateuno", HTTP_POST, unoOtaDone, unoOtaUpload);
    uiServer.on("/update", HTTP_POST, httpUpdateDone, httpUpdateUpload);
    uiServer.begin();
    wsServer.begin();   // control por WebSocket (la pagina pasa de una conexion por orden a una sola)
    logNetBegin();      // monitor por TCP 83 (sin cable, en pruebas reales)
}

// --------------------------------------------------------------- arduino api
void setup() {
    logBufsInit();          // anillos grandes en el heap: antes de cualquier log
    Serial.begin(115200);
    // La RAM RTC sobrevive a reinicios pero no a un corte de bateria: si venimos de
    // un crash, guarda el anillo anterior en NVS (una escritura por incidencia).
    esp_reset_reason_t rr = esp_reset_reason();
    // Brownout incluido: con 2x18650 y 4 motores, "se reinicia solo" casi siempre
    // es la tension. Guardar el anillo anterior permite ver que paso antes.
    if (rr == ESP_RST_PANIC || rr == ESP_RST_TASK_WDT || rr == ESP_RST_INT_WDT ||
        rr == ESP_RST_WDT || rr == ESP_RST_BROWNOUT) {
        Preferences p;
        if (p.begin("crashlog", false)) {
            p.putBytes("prev", g_log, LOG_SZ);
            p.putUInt("head", g_logHead);
            p.putUInt("len", g_logLen);
            p.end();
        }
    }
    logt("boot", "== arranque: %s(%d) heap=%u min=%u fw=%s ==",
         resetNombre((int)rr), (int)rr, (unsigned)ESP.getFreeHeap(),
         (unsigned)ESP.getMinFreeHeap(), FW_VERSION);
    g_bootN++;   // 1 tras un corte de bateria; el primer logRaw ya lo puso a 0
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);  // arranca apagado: se enciende desde la pagina (LUZ)
    unoSend(O_STOP);

    BP32.setup(&onConnectedController, &onDisconnectedController);
    BP32.enableVirtualDevice(false);
    BP32.enableBLEService(false);

    wifiConnect();  // primero la red: lwip debe estar listo antes de la tarea de la camara
    if (WiFi.status() == WL_CONNECTED) {
        g_netUp = true;
        tlsProbe();         // antes de la camara: aqui sobra heap
        otaBegin();
        httpBegin();
        // v1.45: el chequeo OTA de arranque va en loop(), tras handleClient; si
        // GitHub se cuelga ahi, el robot ya sirve HTTP en vez de quedarse en setup()
    }
    g_camOk = cameraInit();
    if (g_camOk) camBegin();
    if (WiFi.status() == WL_CONNECTED) tlsProbe();  // despues de la camara: comparar
}

void loop() {
    unsigned long tLoop = micros();
    if (BP32.update()) processControllers();
    sonarRead();  // distancia del UNO (linea "D:<cm>")
    static bool otaBoot = false;  // v1.45: chequeo OTA de arranque, una sola vez y ya en loop()

    // v1.35: si el arranque no encontro red, se reintenta aqui sin bloquear. Al
    // primer enlace tardio hay que levantar los servidores, que en setup() no se
    // arrancaron (si no, habria WiFi pero ni pagina ni OTA).
    wifiRetry();
    if (WiFi.status() == WL_CONNECTED && !g_netUp) {
        g_netUp = true;
        otaBegin();
        httpBegin();
        logf("wifi: enlace tardio %s ip=%s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
        // v1.45: el chequeo OTA se hace abajo, tras handleClient (vale tambien en enlace tardio)
    }

    if (WiFi.status() == WL_CONNECTED) { ArduinoOTA.handle(); uiServer.handleClient(); wsPoll(); }

    // v1.45: chequeo OTA de arranque una sola vez, con los servidores ya atendiendo
    if (WiFi.status() == WL_CONNECTED && !otaBoot && millis() > 8000) {
        otaBoot = true;
        otaDesdeRelease();
        unoDesdeRelease();
    }

    // reafirma la ultima orden (el UNO la mantiene en bucle)
    static unsigned long last = 0;
    if (!g_unoBusy && millis() - last > 200) { last = millis(); unoSend(g_order); }

    // Estado del WiFi: se registra solo cuando cambia. Un corte en mitad de una
    // prueba aparece aqui como "cae" + "enlace", con la hora del uptime.
    static int wlPrev = -1;
    int wl = (int)WiFi.status();
    if (wl != wlPrev) {
        if (wl == WL_CONNECTED) {
            if (wlPrev != -1) g_wifiReconn++;
            logt("wifi", "enlace %s ip=%s rssi=%d", WiFi.SSID().c_str(),
                 WiFi.localIP().toString().c_str(), WiFi.RSSI());
        } else if (wlPrev == WL_CONNECTED) {
            logt("wifi", "cae: estado %d", wl);
        }
        wlPrev = wl;
    }

    // Latido: si deja de salir, el robot se colgo (y el hueco dice cuando).
    static unsigned long lastHb = 0;
    if (millis() - lastHb > 15000) {
        lastHb = millis();
        logt("hb", "up=%lus heap=%u min=%u rssi=%d modo=%d tx=%lu ord=%lu loopmax=%luus",
             millis() / 1000, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
             WiFi.RSSI(), g_modo, (unsigned long)g_unoTx, (unsigned long)g_orders,
             (unsigned long)g_loopMaxUs);
        g_loopMaxUs = 0;
    }
    unsigned long dLoop = micros() - tLoop;
    if (dLoop > g_loopMaxUs) g_loopMaxUs = dLoop;
    delay(2);
}
