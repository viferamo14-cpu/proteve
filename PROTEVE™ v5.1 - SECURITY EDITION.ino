/*
 * PROTEVE™ v5.1 - SECURITY EDITION + Gráfico Tempo Real
 * CORRIGIDO DEFINITIVAMENTE:
 * - Gráfico com altura fixa (não estica mais!)
 * - Uso de String(F(...)) para evitar erro de compilação com F()
 * - Sem tela branca
 */

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "time.h"

// === CONFIGURAÇÕES ===
const char* WIFI_SSID = "Pedrita";
const char* WIFI_PASSWORD = "28012021";
const char* DEVICE_ID = "PROTEVE-001";
const char* CLIENT_NAME = "Cliente Teste";

const char* WEB_USER = "admin";
const char* WEB_PASS = "proteve123";

const String BOT_TOKEN = "8298602495:AAEE50GlO_v5ECrVK6up9YB28_t8L4cWRyc";
const String CHAT_ID = "8144299529";

const char* ntpServer = "pool.ntp.org";
const long  gmtOffset_sec = -10800;
const int   daylightOffset_sec = 0;

#define RELAY_PIN 26
#define TENSAO_NOMINAL 220.0
#define TENSAO_CRITICA_MIN 190.0
#define TENSAO_CRITICA_MAX 250.0
#define TEMPO_REARME 30000
#define TEMPO_LOCKOUT 900000
#define TEMPO_ESTABILIDADE 180000

enum EstadoSistema { ESTADO_OPERACIONAL, ESTADO_ALERTA, ESTADO_DESARME, ESTADO_REARME, ESTADO_LOCKOUT };
enum StatusFase { FASE_NORMAL, FASE_PRECARIA, FASE_SURTO, FASE_QUEDA, FASE_FALTA };

struct DadosFase { float tensao, corrente, potencia, fp; StatusFase status; String statusStr; };
struct Evento { String ts; String cod, desc, fase; float val; };

WebServer server(80);

DadosFase faseA, faseB, faseC;
float frequencia = 60.0, energiaTotal = 0.0, potenciaTotal = 0.0, temperaturaESP = 45.0;
EstadoSistema estadoAtual = ESTADO_OPERACIONAL;
String estadoStr = "OPERACIONAL";
bool relayState = true, simulando = true;
int tentativasRearme = 0;
unsigned long inicioLockout = 0, inicioRearme = 0, lastRead = 0, inicioEstabilidade = 0;
bool aguardandoRearme = false;
Evento logEventos[20];
int logIndex = 0;

bool statusRelePrincipal = true, statusContatora = true;
String diagnosticoHardware = "SISTEMA OK";

unsigned long tempoInativoTotal = 0, inicioInatividade = 0;
int contagemSurtos = 0, contagemSubtensao = 0, contagemFaltas = 0;
float energiaNoUltimoRelatorio = 0;
int ultimaHoraRelatorio = -1;

// === FUNÇÕES DE BASE ===
String getHoraAtual() {
  struct tm timeinfo;
  if(!getLocalTime(&timeinfo)) return "00:00:00";
  char b[9]; sprintf(b, "%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
  return String(b);
}

String getDataAtual() {
  struct tm timeinfo;
  if(!getLocalTime(&timeinfo)) return "00/00/00";
  char b[9]; sprintf(b, "%02d/%02d/%02d", timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year % 100);
  return String(b);
}

void enviarTelegram(String mensagem) {
  if (WiFi.status() == WL_CONNECTED) {
    WiFiClientSecure client; client.setInsecure();
    HTTPClient http;
    String url = "https://api.telegram.org/bot" + BOT_TOKEN + "/sendMessage?chat_id=" + CHAT_ID + "&text=" + mensagem + "&parse_mode=Markdown";
    url.replace(" ", "%20"); url.replace("\n", "%0A");
    if (http.begin(client, url)) { http.GET(); http.end(); }
  }
}

void addEvento(String c, String d, String f = "", float v = 0) {
  logEventos[logIndex] = {getHoraAtual(), c, d, f, v};
  logIndex = (logIndex + 1) % 20;
  if (c == "E001") contagemSurtos++;
  else if (c == "E002") contagemSubtensao++;
  else if (c == "E003") contagemFaltas++;
}

StatusFase analisarTensao(float t) {
  if (t < 50) return FASE_FALTA;
  if (t > TENSAO_CRITICA_MAX) return FASE_SURTO;
  if (t < TENSAO_CRITICA_MIN) return FASE_QUEDA;
  return FASE_NORMAL;
}

String statusToStr(StatusFase s) {
  switch(s) {
    case FASE_NORMAL: return "NORMAL";
    case FASE_PRECARIA: return "PRECARIA";
    case FASE_SURTO: return "SURTO";
    case FASE_QUEDA: return "QUEDA";
    case FASE_FALTA: return "FALTA";
  }
  return "?";
}

void simularFase(DadosFase &f, String n) {
  if (!simulando) return;
  f.tensao = TENSAO_NOMINAL + random(-10, 11) + (random(0, 100) / 100.0);
  f.corrente = (relayState) ? (12.0 + random(-5, 6) + (random(0, 100) / 100.0)) : 0;
  f.fp = (relayState) ? (0.88 + (random(0, 10) / 100.0)) : 0;
  f.potencia = f.tensao * f.corrente * f.fp;

  if (random(0, 100) < 1) {
    int t = random(0, 2);
    if (t == 0) f.tensao = 255 + random(0, 20);
    else f.tensao = 160 - random(0, 20);
  }

  f.status = analisarTensao(f.tensao);
  f.statusStr = statusToStr(f.status);
}

void lerSensores() {
  simularFase(faseA, "A"); simularFase(faseB, "B"); simularFase(faseC, "C");
  frequencia = 60.0 + (random(-2, 3) / 10.0);
  potenciaTotal = faseA.potencia + faseB.potencia + faseC.potencia;
  energiaTotal += (potenciaTotal / 3600.0) / 1000.0;
  temperaturaESP = 42.0 + (random(0, 100) / 10.0);
}

void auditoriaHierarquica() {
  bool redeOk = (faseA.status == FASE_NORMAL && faseB.status == FASE_NORMAL && faseC.status == FASE_NORMAL);
  bool temCarga = (potenciaTotal > 20.0);
  if (redeOk && relayState && !temCarga) {
    statusRelePrincipal = false; diagnosticoHardware = "FALHA: RELE PRINCIPAL";
  } else if (statusRelePrincipal && relayState && !temCarga && (faseA.tensao > 100)) {
    statusContatora = false; diagnosticoHardware = "FALHA: CONTATORA";
  } else {
    statusRelePrincipal = true; statusContatora = true; diagnosticoHardware = "SISTEMA OPERACIONAL";
  }
}

void enviarRelatorioDiario() {
  float consumoNoPeriodo = energiaTotal - energiaNoUltimoRelatorio;
  energiaNoUltimoRelatorio = energiaTotal;
  String r = "RELATÓRIO DE PERFORMANCE PROTEVE\n";
  r += "Data: " + getDataAtual() + " | Hora: " + getHoraAtual() + "\n";
  r += "Cliente: " + String(CLIENT_NAME) + "\n\n";
  r += "*Consumo:* " + String(consumoNoPeriodo, 3) + " kWh\n";
  r += "*Tempo Inativo:* " + String(tempoInativoTotal / 60) + " min\n\n";
  r += "*Anomalias:*\n";
  r += "• Surtos: " + String(contagemSurtos) + "\n";
  r += "• Quedas: " + String(contagemSubtensao) + "\n";
  r += "• Faltas: " + String(contagemFaltas) + "\n\n";
  r += "*Status Hardware:* " + diagnosticoHardware + "\n";
  r += "*Status Sistema:* " + estadoStr;
  enviarTelegram(r);
}

void verificarProtecao() {
  bool redeEstavel = (faseA.status == FASE_NORMAL) && (faseB.status == FASE_NORMAL) && (faseC.status == FASE_NORMAL);

  if (!relayState) {
    if (inicioInatividade == 0) inicioInatividade = millis();
    else { tempoInativoTotal += (millis() - inicioInatividade) / 1000; inicioInatividade = millis(); }
  } else { inicioInatividade = 0; }

  struct tm timeinfo;
  if (getLocalTime(&timeinfo)) {
    int hora = timeinfo.tm_hour;
    if ((hora == 8 || hora == 20) && hora != ultimaHoraRelatorio) {
      enviarRelatorioDiario();
      ultimaHoraRelatorio = hora;
    }
  }

  if (estadoAtual == ESTADO_LOCKOUT) {
    if (redeEstavel) {
      if (inicioEstabilidade == 0) inicioEstabilidade = millis();
      else if (millis() - inicioEstabilidade >= TEMPO_ESTABILIDADE) {
        tentativasRearme = 0; estadoAtual = ESTADO_OPERACIONAL; estadoStr = "OPERACIONAL";
        relayState = true; digitalWrite(RELAY_PIN, HIGH);
        addEvento("S020", "Rearme Antecipado", "", 0);
        enviarTelegram("*PROTEVE: REARME INTELIGENTE*\nRede estável por 3 min. Energia restaurada.");
        inicioEstabilidade = 0; return;
      }
    } else { inicioEstabilidade = 0; }
    if (millis() - inicioLockout >= TEMPO_LOCKOUT) {
      tentativasRearme = 0; estadoAtual = ESTADO_REARME; estadoStr = "REARME";
      inicioRearme = millis(); aguardandoRearme = true;
    }
    return;
  }
  if (aguardandoRearme) {
    if (millis() - inicioRearme >= TEMPO_REARME) {
      if (redeEstavel) {
        relayState = true; digitalWrite(RELAY_PIN, HIGH);
        estadoAtual = ESTADO_OPERACIONAL; estadoStr = "OPERACIONAL"; aguardandoRearme = false;
        addEvento("S001", "Rearme OK", "", 0);
        enviarTelegram("*PROTEVE: SISTEMA REARMADO*");
      } else {
        tentativasRearme++;
        if (tentativasRearme >= 3) {
          estadoAtual = ESTADO_LOCKOUT; estadoStr = "LOCKOUT";
          inicioLockout = millis(); aguardandoRearme = false;
          enviarTelegram("*PROTEVE: LOCKOUT ATIVADO*\n3 tentativas de rearme falharam.");
        } else { inicioRearme = millis(); }
      }
    }
    return;
  }
  if (!redeEstavel && relayState) {
    relayState = false; digitalWrite(RELAY_PIN, LOW);
    String motivo = (faseA.status >= FASE_SURTO) ? faseA.statusStr : (faseB.status >= FASE_SURTO) ? faseB.statusStr : faseC.statusStr;
    String fp = (faseA.status >= FASE_SURTO) ? "A" : (faseB.status >= FASE_SURTO) ? "B" : "C";
    float vp = (faseA.status >= FASE_SURTO) ? faseA.tensao : (faseB.status >= FASE_SURTO) ? faseB.tensao : faseC.tensao;

    addEvento("E010", "DESARME: " + motivo, fp, vp);
    aguardandoRearme = true; inicioRearme = millis();
    estadoAtual = ESTADO_REARME; estadoStr = "REARME";

    String m = "*PROTEVE: DESARME (RAIO-X)*\n";
    m += "• *Motivo:* " + motivo + " na Fase " + fp + " (" + String(vp, 1) + "V)\n";
    m += "• *Status das Fases:* \n";
    m += " A: " + String(faseA.tensao, 1) + "V (" + faseA.statusStr + ")\n";
    m += " B: " + String(faseB.tensao, 1) + "V (" + faseB.statusStr + ")\n";
    m += " C: " + String(faseC.tensao, 1) + "V (" + faseC.statusStr + ")\n";
    enviarTelegram(m);
  }
}

// === INTERFACE WEB ===
bool checkAuth() {
  if (!server.authenticate(WEB_USER, WEB_PASS)) {
    server.requestAuthentication();
    return false;
  }
  return true;
}

void handleAPI() {
  if (!checkAuth()) return;
  String j = "{\"id\":\"" + String(DEVICE_ID) + "\",\"hora\":\"" + getHoraAtual() + "\",\"data\":\"" + getDataAtual() + "\",";
  j += "\"estado\":\"" + estadoStr + "\",\"estado_id\":" + String(estadoAtual) + ",\"rele\":" + String(relayState ? "true" : "false") + ",";
  j += "\"kwh\":" + String(energiaTotal, 2) + ",\"inativo\":" + String(tempoInativoTotal / 60) + ",\"surtos\":" + String(contagemSurtos) + ",";
  j += "\"quedas\":" + String(contagemSubtensao) + ",\"faltas\":" + String(contagemFaltas) + ",\"freq\":" + String(frequencia, 1) + ",";
  j += "\"temp\":" + String(temperaturaESP, 1) + ",\"diag\":\"" + diagnosticoHardware + "\",";
  j += "\"stRele\":" + String(statusRelePrincipal ? "true" : "false") + ",\"stCont\":" + String(statusContatora ? "true" : "false") + ",";

  long timeLeft = 0;
  if (estadoAtual == ESTADO_REARME) timeLeft = (TEMPO_REARME - (millis() - inicioRearme)) / 1000;
  else if (estadoAtual == ESTADO_LOCKOUT) timeLeft = (TEMPO_LOCKOUT - (millis() - inicioLockout)) / 60000;
  j += "\"timeLeft\":" + String(timeLeft) + ",\"estab\":" + String(inicioEstabilidade > 0 ? (TEMPO_ESTABILIDADE - (millis() - inicioEstabilidade)) / 1000 : 0) + ",";
  j += "\"A\":{\"v\":" + String(faseA.tensao,1) + ",\"i\":" + String(faseA.corrente,1) + ",\"p\":" + String(faseA.potencia,0) + ",\"s\":\"" + faseA.statusStr + "\",\"fp\":" + String(faseA.fp,2) + "},";
  j += "\"B\":{\"v\":" + String(faseB.tensao,1) + ",\"i\":" + String(faseB.corrente,1) + ",\"p\":" + String(faseB.potencia,0) + ",\"s\":\"" + faseB.statusStr + "\",\"fp\":" + String(faseB.fp,2) + "},";
  j += "\"C\":{\"v\":" + String(faseC.tensao,1) + ",\"i\":" + String(faseC.corrente,1) + ",\"p\":" + String(faseC.potencia,0) + ",\"s\":\"" + faseC.statusStr + "\",\"fp\":" + String(faseC.fp,2) + "},";
  j += "\"logs\":[";
  for (int i = 0; i < 15; i++) {
    int idx = (logIndex - 1 - i + 20) % 20;
    if (logEventos[idx].cod.length() > 0) {
      j += "{\"t\":\"" + logEventos[idx].ts + "\",\"c\":\"" + logEventos[idx].cod + "\",\"d\":\"" + logEventos[idx].desc + "\",\"f\":\"" + logEventos[idx].fase + "\",\"v\":" + String(logEventos[idx].val, 1) + "}";
      if (i < 14 && logEventos[(idx - 1 + 20) % 20].cod.length() > 0) j += ",";
    }
  }
  j += "]}";
  server.send(200, "application/json", j);
}

void handleRoot() {
  if (!checkAuth()) return;

  String h = String(F("<!DOCTYPE html><html lang='pt-BR'><head><meta charset='UTF-8'>"
                     "<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no'>"
                     "<meta name='apple-mobile-web-app-capable' content='yes'><meta name='apple-mobile-web-app-status-bar-style' content='black-translucent'>"
                     "<title>PROTEVE App</title>"
                     "<script src='https://cdn.jsdelivr.net/npm/chart.js'></script>"
                     "<style>"
                     "*{margin:0;padding:0;box-sizing:border-box}body{font-family:system-ui;background:#0a1628;color:#e2e8f0;min-height:100vh;overflow-x:hidden}"
                     ".hd{background:linear-gradient(135deg,#1e3a5f,#0d1829);padding:15px;border-bottom:2px solid #00d4ff;text-align:center;position:sticky;top:0;z-index:100}"
                     ".hd h1{color:#00d4ff;font-size:22px}.hd p{color:#94a3b8;font-size:11px;margin-top:4px}"
                     ".ct{max-width:1100px;margin:0 auto;padding:12px}"
                     ".st{padding:12px;border-radius:8px;text-align:center;font-size:16px;font-weight:700;margin-bottom:12px;transition:all 0.3s}"
                     ".st-ok{background:#059669}.st-al{background:#d97706;color:#000}.st-ds{background:#ea580c}"
                     ".st-re{background:#2563eb;animation:p 2s infinite}.st-lo{background:#dc2626;animation:p 1s infinite}"
                     "@keyframes p{0%,100%{opacity:1}50%{opacity:.7}}"
                     ".gr{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;margin-bottom:12px}@media(max-width:700px){.gr{grid-template-columns:1fr}}"
                     ".cd{background:#1e293b;border-radius:10px;padding:12px;border:1px solid #334155;transition:all 0.3s}"
                     ".cd.ok{border-left:3px solid #10b981}.cd.al{border-left:3px solid #f59e0b}.cd.cr{border-left:3px solid #ef4444}"
                     ".ch{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px}"
                     ".fn{font-size:16px;font-weight:700}.bg{padding:3px 8px;border-radius:12px;font-size:9px;font-weight:700}"
                     ".b-ok{background:#059669}.b-al{background:#d97706;color:#000}.b-sr{background:#dc2626}.b-qd{background:#ea580c}.b-ft{background:#7c3aed}"
                     ".ds{display:grid;grid-template-columns:repeat(2,1fr);gap:6px}"
                     ".d{background:#0f172a;padding:8px;border-radius:6px;text-align:center}"
                     ".dv{font-size:18px;font-weight:700;color:#00d4ff}.dv.al{color:#f59e0b}.dv.cr{color:#ef4444}"
                     ".dl{font-size:9px;color:#64748b;margin-top:2px;text-transform:uppercase}"
                     ".tt{background:#1e293b;border-radius:10px;padding:12px;margin-bottom:12px;border:1px solid #334155}"
                     ".tt h3{color:#00d4ff;margin-bottom:10px;font-size:12px;text-transform:uppercase}"
                     ".tg{display:grid;grid-template-columns:repeat(5,1fr);gap:8px}@media(max-width:500px){.tg{grid-template-columns:repeat(2,1fr)}}"
                     ".bs{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px}"
                     ".bt{padding:12px 16px;border:none;border-radius:6px;cursor:pointer;font-weight:700;font-size:11px;text-transform:uppercase;flex:1;min-width:100px}"
                     ".bt-on{background:#10b981}.bt-of{background:#ef4444}.bt-rs{background:#8b5cf6}"
                     ".lg{background:#1e293b;border-radius:10px;padding:12px;border:1px solid #334155}"
                     ".lc{max-height:200px;overflow-y:auto}"
                     ".li{padding:6px 8px;background:#0f172a;border-radius:5px;margin-bottom:5px;font-size:10px;border-left:2px solid #334155;display:flex;gap:6px}"
                     ".li.ev{border-left-color:#ef4444}.lt{color:#64748b}.lc2{color:#00d4ff;font-weight:600}"
                     ".diag-box{background:#0f172a;padding:10px;border-radius:8px;margin-top:10px;border:1px solid #00d4ff;text-align:center}"
                     ".diag-text{font-size:14px;font-weight:700;color:#00d4ff}"
                     ".hw-status{display:flex;justify-content:space-around;margin-top:10px;font-size:10px}"
                     ".hw-item{display:flex;align-items:center;gap:5px}.hw-led{width:10px;height:10px;border-radius:50%;background:#64748b}"
                     ".hw-led.on{background:#10b981;box-shadow:0 0 5px #10b981}.hw-led.off{background:#ef4444;box-shadow:0 0 5px #ef4444}"
                     ".chart-container{height:300px;width:100%;margin-top:10px}"  // <<< CORREÇÃO PRINCIPAL: altura fixa
                     "</style></head><body>"));

  h += String(F("<div class='hd'><h1>PROTEVE™ App</h1><p id='dev-info'>")) + String(DEVICE_ID) + String(F(" | Carregando...</p></div>"));
  h += String(F("<div class='ct'><div id='status-bar' class='st st-ok'>CONECTANDO...</div><div class='gr'>"));

  for(int i = 0; i < 3; i++) {
    String f = (i == 0) ? "A" : (i == 1) ? "B" : "C";
    h += String(F("<div id='card-")) + f + String(F("' class='cd ok'><div class='ch'><span class='fn'>Fase ")) + f + String(F("</span><span id='stat-")) + f + String(F("' class='bg b-ok'>NORMAL</span></div>"));
    h += String(F("<div class='ds'><div class='d'><div id='v-")) + f + String(F("' class='dv'>0V</div><div class='dl'>Tensão</div></div>"));
    h += String(F("<div class='d'><div id='i-")) + f + String(F("' class='dv'>0A</div><div class='dl'>Corrente</div></div>"));
    h += String(F("<div class='d'><div id='p-")) + f + String(F("' class='dv'>0W</div><div class='dl'>Potência</div></div>"));
    h += String(F("<div class='d'><div id='fp-")) + f + String(F("' class='dv'>0.0</div><div class='dl'>FP</div></div></div></div>"));
  }

  h += String(F("</div><div class='tt'><h3>Auditoria de Hierarquia</h3><div class='diag-box'><div id='diag-msg' class='diag-text'>ANALISANDO HARDWARE...</div>"));
  h += String(F("<div class='hw-status'><div class='hw-item'><div id='led-rele' class='hw-led'></div><span>Relé Principal</span></div>"));
  h += String(F("<div class='hw-item'><div id='led-cont' class='hw-led'></div><span>Contatora</span></div></div></div></div>"));

  // Gráfico com container de altura fixa
  h += String(F("<div class='tt' style='margin-top:20px'><h3>Gráfico de Tensão (Últimos 30 minutos)</h3>"));
  h += String(F("<div class='chart-container'><canvas id='voltageChart'></canvas></div></div>"));

  h += String(F("<div class='tt'><div class='tg'>"));
  h += String(F("<div class='d'><div id='m-kwh' class='dv'>0.00</div><div class='dl'>kWh Total</div></div>"));
  h += String(F("<div class='d'><div id='m-ina' class='dv'>0m</div><div class='dl'>Inativo</div></div>"));
  h += String(F("<div class='d'><div id='m-hz' class='dv'>60.0</div><div class='dl'>Freq Hz</div></div>"));
  h += String(F("<div class='d'><div id='m-temp' class='dv'>0°C</div><div class='dl'>Temp ESP</div></div>"));
  h += String(F("<div class='d'><div id='m-rele' class='dv'>ON</div><div class='dl'>Relé ESP</div></div>"));
  h += String(F("</div><div class='bs'>"));
  h += String(F("<button class='bt bt-on' onclick=\"cmd('/ligar')\">Ligar</button>"));
  h += String(F("<button class='bt bt-of' onclick=\"cmd('/desligar')\">Desligar</button>"));
  h += String(F("<button class='bt bt-rs' onclick=\"cmd('/reset')\">Reset</button></div></div>"));

  h += String(F("<div class='lg'><h3>Log de Eventos</h3><div id='log-cont' class='lc'></div></div></div>"));

  h += String(F("<script>"));
  h += String(F("const ctx = document.getElementById('voltageChart').getContext('2d');"));
  h += String(F("const chart = new Chart(ctx, {type: 'line', data: {labels: [], datasets: ["));
  h += String(F("{label: 'Fase A', data: [], borderColor: '#f59e0b', tension: 0.2, fill: false},")); 
  h += String(F("{label: 'Fase B', data: [], borderColor: '#10b981', tension: 0.2, fill: false},")); 
  h += String(F("{label: 'Fase C', data: [], borderColor: '#3b82f6', tension: 0.2, fill: false}"));
  h += String(F("]}, options: {responsive: true, maintainAspectRatio: false, scales: {"));
  h += String(F("x: {display: true, title: {display: true, text: 'Tempo'}},"));
  h += String(F("y: {suggestedMin: 180, suggestedMax: 260, title: {display: true, text: 'Tensão (V)'}}"));
  h += String(F("}, plugins: {legend: {position: 'top'}}}});"));
  h += String(F("let history = {times: [], A: [], B: [], C: []}; const maxPoints = 180;"));
  h += String(F("function updateChart(d){"));
  h += String(F("  const now = new Date().toLocaleTimeString('pt-BR', {hour:'2-digit', minute:'2-digit', second:'2-digit'});"));
  h += String(F("  history.times.push(now); history.A.push(d.A.v); history.B.push(d.B.v); history.C.push(d.C.v);"));
  h += String(F("  if(history.times.length > maxPoints){ history.times.shift(); history.A.shift(); history.B.shift(); history.C.shift(); }"));
  h += String(F("  chart.data.labels = history.times; chart.data.datasets[0].data = history.A;"));
  h += String(F("  chart.data.datasets[1].data = history.B; chart.data.datasets[2].data = history.C;"));
  h += String(F("  chart.update();"));
  h += String(F("}"));
  h += String(F("function update(){fetch('/api').then(r=>r.json()).then(d=>{"));
  h += String(F("  let stText = d.estado; if(d.estado_id==3) stText += ' ('+d.timeLeft+'s)'; if(d.estado_id==4) stText += ' ('+d.timeLeft+'m)';"));
  h += String(F("  if(d.estab > 0) stText += ' [Estável: '+d.estab+'s]';"));
  h += String(F("  document.getElementById('dev-info').innerText=d.id+' | '+d.data+' '+d.hora;"));
  h += String(F("  const s=document.getElementById('status-bar');s.innerText=stText;s.className='st '+(d.estado_id==0?'st-ok':d.estado_id==1?'st-al':d.estado_id==2?'st-ds':d.estado_id==3?'st-re':'st-lo');"));
  h += String(F("  ['A','B','C'].forEach(f=>{const fd=d[f];document.getElementById('v-'+f).innerText=fd.v+'V';document.getElementById('i-'+f).innerText=fd.i+'A';document.getElementById('p-'+f).innerText=fd.p+'W';document.getElementById('fp-'+f).innerText=fd.fp;"));
  h += String(F("  document.getElementById('stat-'+f).innerText=fd.s;document.getElementById('card-'+f).className='cd '+(fd.s=='NORMAL'?'ok':fd.s=='PRECARIA'?'al':'cr');});"));
  h += String(F("  document.getElementById('m-kwh').innerText=d.kwh;document.getElementById('m-ina').innerText=d.inativo+'m';document.getElementById('m-hz').innerText=d.freq;document.getElementById('m-temp').innerText=d.temp+'°C';"));
  h += String(F("  document.getElementById('m-rele').innerText=d.rele?'ON':'OFF';"));
  h += String(F("  document.getElementById('diag-msg').innerText=d.diag;document.getElementById('led-rele').className='hw-led '+(d.stRele?'on':'off');document.getElementById('led-cont').className='hw-led '+(d.stCont?'on':'off');"));
  h += String(F("  let lh='';d.logs.forEach(l=>{lh+='<div class=\"li '+(l.c.startsWith(\"E\")?\"ev\":\"\")+'\"><span class=\"lt\">'+l.t+'</span><span class=\"lc2\">'+l.c+'</span><span>'+l.d+(l.f?' F'+l.f:'')+(l.v?' '+l.v+'V':'')+'</span></div>';});"));
  h += String(F("  document.getElementById('log-cont').innerHTML=lh;"));
  h += String(F("  updateChart(d);"));
  h += String(F("});}"));
  h += String(F("setInterval(update,2000);update();"));
  h += String(F("function cmd(u){fetch(u).then(r=>{if(r.status==401)location.reload();else update();});}"));
  h += String(F("</script></body></html>"));

  server.send(200, "text/html", h);
}

void handleLigar() {
  if (!checkAuth()) return;
  relayState = true; digitalWrite(RELAY_PIN, HIGH);
  estadoAtual = ESTADO_OPERACIONAL; estadoStr = "OPERACIONAL";
  addEvento("S011", "Ligado via App", "", 0);
  enviarTelegram("*PROTEVE: LIGADO VIA APP*");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleDesligar() {
  if (!checkAuth()) return;
  relayState = false; digitalWrite(RELAY_PIN, LOW);
  addEvento("S012", "Desligado via App", "", 0);
  enviarTelegram("*PROTEVE: DESLIGADO VIA APP*");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleReset() {
  if (!checkAuth()) return;
  tentativasRearme = 0; aguardandoRearme = false; relayState = true;
  digitalWrite(RELAY_PIN, HIGH); estadoAtual = ESTADO_OPERACIONAL; estadoStr = "OPERACIONAL";
  addEvento("S003", "Reset manual", "", 0);
  enviarTelegram("*PROTEVE: RESET MANUAL*");
  server.send(200, "application/json", "{\"ok\":true}");
}

void setup() {
  Serial.begin(115200);
  pinMode(RELAY_PIN, OUTPUT); digitalWrite(RELAY_PIN, HIGH);
  faseA = {220, 15, 3000, 0.92, FASE_NORMAL, "NORMAL"};
  faseB = {220, 15, 3000, 0.92, FASE_NORMAL, "NORMAL"};
  faseC = {220, 15, 3000, 0.92, FASE_NORMAL, "NORMAL"};
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) delay(500);
  configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  struct tm timeinfo; while(!getLocalTime(&timeinfo)) delay(1000);
  server.on("/", handleRoot);
  server.on("/api", handleAPI);
  server.on("/ligar", handleLigar);
  server.on("/desligar", handleDesligar);
  server.on("/reset", handleReset);
  server.begin();
  enviarTelegram("*PROTEVE ONLINE*\nSistema v5.1 Security iniciado com sucesso.");
}

void loop() {
  server.handleClient();
  if (millis() - lastRead >= 1000) {
    lerSensores();
    verificarProtecao();
    auditoriaHierarquica();
    lastRead = millis();
  }
}