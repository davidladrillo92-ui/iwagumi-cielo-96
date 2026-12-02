#include <Arduino.h>
#include "cielo_smooth317.h"
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Adafruit_NeoPixel.h>
#include <Preferences.h>
#include <Update.h>
#include <time.h>
#include <sys/time.h>
#include <atomic>
#include <esp_sntp.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_attr.h>
#include <esp_ota_ops.h>
#include <nvs.h>
#include <esp_err.h>
#include "cielo_nvs_safe.h"
#include "cielo_profile_transaction.h"
#include "cielo_storage_policy.h"
#include "cielo_profile_fs.h"
#include "cielo_curve_storage.h"
#include "cielo_wifi_nvs.h"
#include "cielo_littlefs_readonly.h"
#include <mbedtls/sha256.h>
#include "cielo_engine.h"
#include "profiles_generated.h"
#include "cielo_profile_store.h"
#include "cielo_curve_policy.h"
#include "cielo_ble_queue.h"
#include "cielo_ble_worker.h"
#include "cielo_ble_presence.h"
#include "cielo_night_safety.h"
#include "cielo_security_policy.h"
#include "cielo_diagnostic_policy.h"
#include "cielo_diagnostic_evidence.h"
#include "cielo_ui.h"
#include "cielo_pwa_assets.h"
#include "cielo_maintenance.h"
#include "cielo_worklight.h"
#include "cielo_ble_recovery.h"
#include "cielo_ble_blockage.h"
#include "cielo_ble_selective.h"
#include "cielo_pv_day_recovery.h"
#include "cielo_ota_validation.h"
#include "cielo_autonomy_policy.h"
#include "cielo_restart_journal.h"
#include "cielo_cadence_diagnostics.h"
#include "cielo_clock_evidence.h"
#include "cielo_recovery313.h"
#include "cielo_recovery314.h"
#include "cielo_history314.h"
#include "cielo_history315.h"
#include "cielo_report315.h"
#include "cielo_health314.h"
#include "cielo_recovery315.h"
#include "cielo_recovery315_dev2.h"

// TLS is not started in this LAN edition. Keep an explicit stack margin for HTTP/OTA.
static constexpr size_t CIELO_LOOP_STACK_BYTES=16384;
SET_LOOP_TASK_STACK_SIZE(CIELO_LOOP_STACK_BYTES);

#if __has_include("local_config.h")
#include "local_config.h"
#endif
#ifndef CIELO_WIFI_SSID
#define CIELO_WIFI_SSID ""
#endif
#ifndef CIELO_WIFI_PASSWORD
#define CIELO_WIFI_PASSWORD ""
#endif
#ifndef CIELO_ENABLE_OTA
#define CIELO_ENABLE_OTA 1 // OTA LAN sin clave; conserva compatibilidad, integridad y retorno de arranque
#endif

static constexpr const char* VERSION="11.1.0-RC5-RECOVERY3.18-LOWLIGHT-CANDIDATE";
static constexpr const char* CIELO_TZ="CET-1CEST,M3.5.0,M10.5.0/3";
enum class TracePhase : uint32_t {
 Unknown=0, Setup=10, Nvs=20, Profile=30, WifiInit=40, Clock=50,
 WebInit=60, Http=70, Button=80, WifiTick=90, Ble=100, Led=110,
 Idle=120, RescueOpen=130, RescueClose=140
};
struct RtcTrace { uint32_t magic; uint32_t phase; uint32_t check; };
static constexpr uint32_t RTC_TRACE_MAGIC=0xC1E10964UL;
static constexpr uint32_t RTC_TRACE_SALT=0x6B3D821FUL;
RTC_NOINIT_ATTR static volatile RtcTrace rtcTrace;
struct RtcClockWitness {uint32_t magic,epoch,check;};
static constexpr uint32_t RTC_CLOCK_MAGIC=0xC1E13140UL;
RTC_NOINIT_ATTR static volatile RtcClockWitness rtcClockWitness;
static bool rtcClockContinuityTrusted=false;
static uint32_t rtcClockLastRefresh=0;
static uint32_t lastResetTracePhase=0;
static bool lastResetTraceValid=false;
static const char* tracePhaseName(uint32_t p){
 switch(static_cast<TracePhase>(p)){
 case TracePhase::Setup:return "SETUP";
 case TracePhase::Nvs:return "NVS";
 case TracePhase::Profile:return "PERFIL";
 case TracePhase::WifiInit:return "WIFI_INICIO";
 case TracePhase::Clock:return "RELOJ_NTP";
 case TracePhase::WebInit:return "HTTP_INICIO";
 case TracePhase::Http:return "HTTP_ATENCION";
 case TracePhase::Button:return "BOTON";
 case TracePhase::WifiTick:return "WIFI_GESTION";
 case TracePhase::Ble:return "BLE";
 case TracePhase::Led:return "LED";
 case TracePhase::Idle:return "BUCLE_EN_ESPERA";
 case TracePhase::RescueOpen:return "RESCATE_ABRIENDO";
 case TracePhase::RescueClose:return "RESCATE_CERRANDO";
 default:return "NO_DISPONIBLE";
 }
}
static void tracePhase(TracePhase p){
 uint32_t v=static_cast<uint32_t>(p);
 rtcTrace.phase=v;
 rtcTrace.check=RTC_TRACE_MAGIC ^ RTC_TRACE_SALT ^ v;
 rtcTrace.magic=RTC_TRACE_MAGIC;
}

// Conservado solo entre reinicios de software; nunca borrar NVS para recuperar BLE.
RTC_NOINIT_ATTR static cielo96::recovery::Retained bleRecoveryRtc;
static constexpr uint32_t CIELO_BLE_RTC_TRACE_MAGIC=0xC1E10971UL;
struct BleRtcPhaseTrace {
 uint32_t magic,boot,count,check;
 uint32_t at_ms[16],ordinal[16];
 uint8_t phase[16],device[16];
};
RTC_NOINIT_ATTR static BleRtcPhaseTrace bleRtcPhaseTrace;
static bool priorBleRtcTraceValid=false;
static uint32_t bleRtcPhaseChecksum(const BleRtcPhaseTrace& t){
 uint32_t check=CIELO_BLE_RTC_TRACE_MAGIC^t.boot^t.count^0x7A9207F3UL;
 for(uint32_t i=0;i<t.count&&i<16;i++)
  check^=t.at_ms[i]^t.ordinal[i]^(uint32_t(t.phase[i])<<8)^t.device[i];
 return check;
}
static void saveBleRtcPhaseTrace(uint32_t boot){
 const auto history=cielo96::ble_phase_history();
 bleRtcPhaseTrace.magic=0;bleRtcPhaseTrace.boot=boot;bleRtcPhaseTrace.count=history.count;
 for(uint32_t i=0;i<history.count&&i<16;i++){
  const auto&e=history.events[i];
  bleRtcPhaseTrace.at_ms[i]=e.at_ms;bleRtcPhaseTrace.ordinal[i]=e.ordinal;
  bleRtcPhaseTrace.phase[i]=e.phase;bleRtcPhaseTrace.device[i]=e.device;
 }
 bleRtcPhaseTrace.check=bleRtcPhaseChecksum(bleRtcPhaseTrace);
 bleRtcPhaseTrace.magic=CIELO_BLE_RTC_TRACE_MAGIC;
}

static cielo96::recovery::Supervisor bleSupervisor;
static bool bleRecoveryBoot=false,bleRecoveryBootPvSafe=false,bleRecoveryExhausted=false;
static WebServer srv(80);
static Preferences prefs;
static cielo96::storage::LittlefsReadonlyProbe littlefsReadonly;
static cielo96::storage::CurveStore curveFs(littlefsReadonly);
static const char* loadedCurveBackend="DEFAULT_RAM";
static cielo96::ProfileImage profile;
static cielo::ble::Scheduler queue(3500,250,2000);
static bool bleReady=false, profileRecovery=false, wifiApOn=false;
static bool mdnsReady=false;
static uint32_t mdnsLastAttempt=0;
static bool phoneSyncedThisBoot=false;
static std::atomic<bool> ntpSyncedThisBoot{false};
static void cieloNtpSynced(struct timeval*){ntpSyncedThisBoot.store(true);}
static bool clockEvidenceTrusted();
static bool wifiCoexistReady(){
 wifi_ps_type_t ps=WIFI_PS_NONE;
 return esp_wifi_get_ps(&ps)==ESP_OK && ps!=WIFI_PS_NONE;
}
static const char* wifiSleepName(){
 wifi_ps_type_t ps=WIFI_PS_NONE;
 if(esp_wifi_get_ps(&ps)!=ESP_OK)return "NO_DISPONIBLE";
 if(ps==WIFI_PS_NONE)return "NONE_INCOMPATIBLE_BLE";
 if(ps==WIFI_PS_MIN_MODEM)return "MIN_MODEM";
 if(ps==WIFI_PS_MAX_MODEM)return "MAX_MODEM";
 return "DESCONOCIDO";
}
static bool blePilotRequested=false, blePilotAttempted=false, rescueOpen=false;
static uint8_t bleInitFailures=0;
static uint32_t bleInitRetryAt=0;
// 3.14: boot telemetry only; no change to BLE, OTA or lighting scheduling.
static uint32_t bootBleStartMs=0, bootBaseHealthyMs=0, bootCurvesResumeMs=0;
static uint32_t bootFirstGattMs[2]={0,0};
struct LabState {
 bool running=false;
 uint32_t started=0,lastSample=0,samples=0;
 int16_t rssiMin=127,rssiMax=-127;
 uint32_t heapMin=UINT32_MAX,heapLargestMin=UINT32_MAX;
 uint32_t baselineWifiDrops=0,baselineBleErrors=0,baselineHttp=0;
 uint32_t loopLast=0,loopMaxGapMs=0;
 uint32_t scanRequests=0,scanCompleted=0,scanRejects=0,scanTimeouts=0,scanStartedMs=0;
 bool scanPending=false;
 cielo96::BleScanResult lastScan{};
 uint32_t browserSamples=0,browserAvgMs=0,browserMaxMs=0;
 bool txArmed=false;
 uint32_t txUntil=0,txArmCount=0,txBlocked=0;
 uint32_t probeRequests=0,probeCompleted=0,probeRejected=0,probeTimeouts=0,probeStartedMs=0;
 bool probePending=false;
 cielo96::BleProbeResult probeResults[2]{};
 uint32_t dryRunChecks=0;
 uint32_t dryRunChecksum=0;
 uint8_t pvSimR=0,pvSimG=0,pvSimB=0,pvSimBrightness=0;
 uint8_t chSimR=0,chSimG=0,chSimB=0;
};
static LabState lab;
static constexpr uint32_t LAB_TX_WINDOW_MS=90000UL;
static bool customResumePending=false;
static uint32_t customResumeRequested=0,customResumeOk=0,customResumeFailed=0;
static uint32_t customNextRequestId=1,customExpectedRequestId=0,customStaleResponses=0;
static uint32_t nextCustomResumeId(){if(++customNextRequestId==0)++customNextRequestId;return customNextRequestId;}
static String customResumeLast="Sin probar";
static uint32_t customResumeLastMs=0;
static uint8_t contrastStage=0;
static uint32_t contrastStartedAt=0,contrastManualAt=0;
static bool contrastObserved=false;
static const char* contrastStageName(){
 switch(contrastStage){
  case 1:return "enviando_30";case 2:return "esperando_confirmacion_visual";
  case 3:return "error_manual";case 4:return "restaurando_curva";
  case 5:return "retorno_gatt_ok_verificar_luz";case 6:return "error_retorno";
  case 7:return "ensayo_caducado";default:return "sin_prueba";
 }
}
static bool labTxEnabled(){
 return lab.txArmed && (int32_t)(lab.txUntil-millis())>0 &&
        bleReady && !rescueOpen && wifiCoexistReady();
}
static bool apProtected=false;
static uint32_t rescueUntil=0, lastIndicatorAt=0;
static constexpr uint8_t CIELO_LED_GPIO=35; // AtomS3 Lite C124: onboard WS2812C
static Adafruit_NeoPixel statusPixel(1,CIELO_LED_GPIO,NEO_GRB+NEO_KHZ800);
static void statusLedTick(){
 const uint32_t now=millis();
 if(now-lastIndicatorAt<600)return;
 lastIndicatorAt=now;
 uint32_t color=0;
 if(rescueOpen)color=statusPixel.Color(15,0,20); // Violet: read-only rescue
 else if(!wifiApOn)color=statusPixel.Color(17,5,0); // Amber: AP startup
 else if(WiFi.status()!=WL_CONNECTED)color=statusPixel.Color(0,0,17); // Blue: private AP
 else if(!bleReady)color=statusPixel.Color(0,17,17); // Cyan: Wi-Fi ready / BLE off
 else color=statusPixel.Color(0,17,0); // Green: BLE worker initialized
 statusPixel.setPixelColor(0,color);statusPixel.show();
}
static bool pezManual=false,chiManual=false,chiCieloNight=false,chiAutoPending=false;
static bool cieloPvRun=false,cieloChRun=false,cieloChWasDriven=false;
static bool cieloAlwaysOn=false,cieloResumePending=false;
static cielo96::autonomy::Retry chReconnect;
static cielo96::dev2::Recovery isolated315[2];
static uint32_t isolatedReturnAvoided315=0;
static bool chSelectiveHold=false;
static uint32_t chSelectiveEpisodes=0;
enum class PvSafetyState:uint8_t {Paused,Active,Degraded,OffPending,OffRetrying,OffGattOk};
static PvSafetyState pvSafety=PvSafetyState::Paused;
static bool pvOffObligation=false,pvControlDesired=false;
static bool pvDayRecoveryPending=false;
static uint32_t pvDayRecoveryStarted=0,pvDayRecoveryAttempts=0,pvDayRecoveryGattOk=0;
static uint32_t pvOffFailedResults315=0,pvOffQueueRejects315=0;
static uint32_t pvOffNextTry=0,pvOffLastTry=0,pvOffLastGatt=0,pvOffAttempts=0,pvOffScheduled=0,pvOffFailures=0,pvRetryNext=0,pvOffInFlightSeq=0;
static bool pvDisconnectInterlock=false; // OFF must be accepted before any daytime RGB after unexpected link loss.
static uint32_t observedUnexpectedDisconnect[2]={0,0};
static uint32_t isolatedChDisconnects=0,pvDisconnectOffSafetyEpisodes=0;
static const char* pvSafetyName(){switch(pvSafety){case PvSafetyState::Active:return "ACTIVA";case PvSafetyState::Degraded:return "DEGRADADA";case PvSafetyState::OffPending:return "APAGADO_PENDIENTE";case PvSafetyState::OffRetrying:return "REINTENTANDO";case PvSafetyState::OffGattOk:return "APAGADO_GATT_OK";default:return "PAUSADA";}}

static uint32_t cieloDaySamples=0,cieloNightSamples=0;
static uint32_t cieloLastSuccessfulPvAt=0,cieloLastSuccessfulChAt=0;
struct CieloTrendSample {uint32_t epoch=0,pv=0,ch=0,pvErrors=0,chErrors=0,heap=0;};
static CieloTrendSample cieloTrend[96]{};
static cielo96::history314::Ring dailyHistory314;
static cielo96::history315::Posix historyIO315;
static cielo96::history315::Store<cielo96::history315::Posix> historyStore315(historyIO315);
static uint32_t reportSequence315=0,reportCompleted315=0,reportFailed315=0;
static uint32_t reportLastMs315=0,reportLastBytes315=0,reportLastHeapBeforeRelease315=0;
static uint32_t reportLastBufferPeak315=0;
static uint32_t historyRejectedSamples315=0;
static uint32_t lastDailyPv=0,lastDailyCh=0,lastDailyPvErr=0,lastDailyChErr=0;
static uint8_t cieloTrendCount=0,cieloTrendHead=0;
static uint32_t cieloTrendLast=0;
static uint32_t largestHeapBlockMin15m=UINT32_MAX;
static uint32_t largestHeapBlockSamples15m=0;
static void cieloTrendTick();
static bool cieloChReturnPending=false,cieloChAwaitResponse=false;
static bool cieloWatchdogTripped=false;
static uint8_t cieloChConsecutiveFailures=0,cieloPvConsecutiveFailures=0,cieloReturnTries=0;
static uint32_t cieloReturnRetryAt=0,cieloStartedAt=0;
static uint32_t cieloPvOrders=0,cieloChOrders=0,cieloPvConfirmed=0,cieloChConfirmed=0;
static uint32_t cieloReturnOk=0,cieloReturnFailed=0,cieloFallbacks=0;
static String cieloReturnReason="Sin solicitar";
static void cieloRequestReturn(const char* reason);
static const char* chSafetyName(){
 if(cieloChReturnPending||cieloChAwaitResponse)return "CONTROL_CEDIENDOSE";
 if(cieloChRun)return "ACTIVA";
 if(cieloChWasDriven)return "CONTROL_CEDIDO_GATT_PENDIENTE";
 return "CONTROL_CEDIDO";
}
static uint32_t pezManualUntil=0,chiManualUntil=0;
static cielo96::smooth317::Planner smooth317;
static cielo96::smooth317::Gate smoothGate317;
static bool smoothManual30=false,smoothEvalSeen317=false;
static uint32_t smoothEvalAt317=0;
static bool smoothTransition317=false;
static uint32_t lastScheduleAt=0,lastWiFiAttempt=0,lastStatusAt=0,otaBytes=0,otaLastChunkAt=0;
static uint32_t lastPvDesiredAt=0,lastChDesiredAt=0;
static cielo96::worklight::Session workLight;
static uint32_t workLightTicks=0;
static String workLightEndReason="Sin sesion previa";
static bool cadenceTrial15=false;
static uint32_t cadenceEndsAt=0,cadenceStartBleErrors=0,cadenceTicks15=0,cadenceTicks30=0;
static uint32_t cadenceSkippedBusy=0,cadenceFallbacks=0;
static cielo96::cadence::Diagnostics cadenceDiagnostics;
static String cadenceFallbackReason="Sin ensayo";
static uint32_t activeCadenceMs(){return cadenceTrial15?15000UL:30000UL;}
static int secondOfDay(){time_t t=time(nullptr);struct tm x{};localtime_r(&t,&x);return (x.tm_hour*60+x.tm_min)*60+x.tm_sec;}

static uint32_t httpCount=0,bleResultCount=0,bleResultErrors=0,bleSoftTimeouts=0;
static uint32_t bleSlowCount=0,bleDurationMax=0,wifiFailures=0;
struct DevTelemetry {uint32_t completed=0,gatt_ok=0,write_calls=0,errors=0,slow=0,last_ms=0,max_ms=0;};
static DevTelemetry devices[2]; // PV and Chihiros. GATT acceptance is not an optical ACK.
static cielo96::BleResult lastBleSpan[2]{};
static uint32_t bleColdDiscoverySlow[2]{},bleWarmSlow[2]{};
static bool lastPvDesired=false,lastChDesired=false,chiAutoAttempted=false;
static cielo::PvValue prevPv{};
static cielo::ChiValue prevCh{};
static bool otaBusy=false,otaAllowed=false,otaSuccess=false,otaError=false;
enum class OtaPhase : uint8_t { Idle, Preparing, Ready, Uploading, Completed, Failed };
struct OtaTransaction {
 OtaPhase phase=OtaPhase::Idle;
 uint32_t started=0;
 bool wasPv=false,wasCh=false,wasAlwaysOn=false;
 bool returnAsked=false,releaseAsked=false;
 String reason="Sin preparacion OTA";
};
static OtaTransaction otaTxn{};
static bool otaCandidateBoot=false,otaCandidateNeedsGATT=false;
static cielo96::ota::HealthyWindow otaHealthyWindow;
static uint8_t otaPrefix[cielo96::ota::prefixBytes]{};
static void otaPreparationTick();
static void otaAbortPreparation(const char* reason);
static char otaExpectedSha[65]{};
static mbedtls_sha256_context otaDigest;
static bool otaDigestStarted=false;
static uint8_t otaDigestOut[32]{};
static String lastBleError="ninguno",lastBackupError="ninguno",lastOtaError="Sin actualizaciones";
// Diagnostico en RAM; recuperacion limitada al slot de curvas redundante.
static size_t lastCurveNvsRequested=0,lastCurveNvsWritten=0;
static const char* lastCurveNvsSlot="sin_intento";
static uint32_t curveNvsFailedAttempts=0;
static uint32_t curveUnchangedSavesSkipped=0,curveNvsSetAttempts=0;
static bool lastCurveRequestUnchanged=false;
struct StorageWriteCount {uint32_t attempts=0,accepted=0;size_t requested=0,acceptedBytes=0;};
static StorageWriteCount restartWrites,diagnosticWrites;
static size_t trackedJournalWrite(const char* key,const void* data,size_t bytes,StorageWriteCount& count){
 ++count.attempts;count.requested+=bytes;
 const size_t written=prefs.putBytes(key,data,bytes);
 if(written==bytes){++count.accepted;count.acceptedBytes+=written;}
 return written; // API acceptance, not a physical sector-write/erase counter.
}
static cielo96::nvssafe::Failure lastCurveNvsFailure=cielo96::nvssafe::Failure::None;
static esp_err_t lastCurveNvsErr=ESP_OK;
static esp_err_t lastCurveNvsStatsErr=ESP_OK;
static const char* lastCurveNvsStage="sin_intento";
static size_t lastCurveNvsFreeBefore=0,lastCurveNvsMinRequired=0;
static bool curveSaveInProgress=false;
static cielo96::profiletxn::Result lastCurveTransaction;
static uint32_t diagWritesSkippedForSpace=0,restartWritesSkippedForSpace=0;
static bool diagPressureDeferred=false;
static uint32_t diagBlobAvoided=0;
static cielo96::health314::OffSummary offSummary314;
static cielo96::health314::Incidents incidents314;
static cielo96::health314::Trend healthTrend314;
static cielo96::health314::BleClass bleClass314[2];
static cielo96::health314::Delivery delivery314[2];
static uint32_t knownProfileGeneration=0,profileCheckpointLastTry=0;
static bool profileCheckpointAttempted=false,profileCheckpointWriteFailed=false,profileFallbackSuspected=false;
static size_t activeDiagnosticReserve(){
 return cielo96::r313::diagnosticReserve(curveFs.ready()&&curveFs.isLittlefs(),sizeof(cielo96::ProfileImage));
}
static bool nvsOptionalHeadroom(size_t margin){
 nvs_stats_t stats{};
 const bool valid=nvs_get_stats("nvs",&stats)==ESP_OK;
 return cielo96::health314::optionalWriteAllowed(valid,stats.free_entries,activeDiagnosticReserve(),margin);
}
static bool nvsPreserveCurveHeadroom(){
 nvs_stats_t stats{};
 if(nvs_get_stats("nvs",&stats)!=ESP_OK)return true; // Fail closed for noncritical writes.
 const size_t reserve=activeDiagnosticReserve();
 return stats.free_entries<reserve;
}
static String storedSSID,storedPass,apPassword;
static cielo96::wificfg::Selection wifiConfigSelection;
static cielo96::wificfg::Result wifiConfigLastSave;
static bool wifiRamStorageVerified=false;
static uint32_t wifiConfigWriteAttempts=0,wifiConfigVerifiedSaves=0,wifiConfigUnchangedSaves=0;
static uint32_t bootMs=0;
static uint64_t bootMonotonicUs=0;
static uint64_t uptimeMillis64(){return cielo96::r313::elapsedMs(bootMonotonicUs,uint64_t(esp_timer_get_time()));}
static uint32_t uptimeSeconds(){return uint32_t(uptimeMillis64()/1000ULL);}
static String uptimeText(uint64_t ms){char b[24];snprintf(b,sizeof(b),"%llu",(unsigned long long)ms);return String(b);}
static constexpr int ATOMS3_BUTTON_GPIO=41;
static uint32_t buttonDownAt=0,otaPhysicalUntil=0;
static bool physicalArmed=false;
static uint32_t previousBootCount=0;
static String priorEvent="ninguno",priorEventDetail="ninguno";
static bool priorBootClean=false;
static bool currentBootMarkedHealthy=false;
static const char* resetReasonName(esp_reset_reason_t r){
 switch(r){
  case ESP_RST_POWERON:return "POWER_ON";
  case ESP_RST_EXT:return "EXTERNAL_RESET";
  case ESP_RST_SW:return "SOFTWARE_RESTART";
  case ESP_RST_PANIC:return "PANIC_EXCEPTION";
  case ESP_RST_INT_WDT:return "INTERRUPT_WATCHDOG";
  case ESP_RST_TASK_WDT:return "TASK_WATCHDOG";
  case ESP_RST_WDT:return "OTHER_WATCHDOG";
  case ESP_RST_BROWNOUT:return "BROWNOUT";
  default:return "OTHER_OR_UNKNOWN";
 }
}
static bool abnormalReset(esp_reset_reason_t r){
 return r==ESP_RST_PANIC||r==ESP_RST_INT_WDT||r==ESP_RST_TASK_WDT||
        r==ESP_RST_WDT||r==ESP_RST_BROWNOUT;
}

static cielo96::restarts::Journal restartJournal;
static bool restartJournalDirty=false;
static uint32_t restartJournalSavedAt=0;
static bool restartJournalWriteFailed315=false;
static const char* restartWriteStatus315="NOT_ATTEMPTED";
static uint32_t bootEpoch=0;
static void flushRestartJournal(){
 if(!restartJournalDirty||uint32_t(millis()-restartJournalSavedAt)<cielo96::r315::restartRetryMs(restartJournalWriteFailed315))return;
 if(curveSaveInProgress||!nvsOptionalHeadroom(16)){restartWritesSkippedForSpace++;restartJournalSavedAt=millis();restartJournalWriteFailed315=true;restartWriteStatus315="DEFERRED_HEADROOM_OR_BUSY";return;}
 // Restart evidence has higher priority than ordinary diagnostics; do not
 // discard a pending restart journal merely because NVS is nearly full.
 restartJournalSavedAt=millis();
 cielo96::restarts::seal(restartJournal);
 restartJournalWriteFailed315=trackedJournalWrite("restart_v2",&restartJournal,sizeof(restartJournal),restartWrites)!=sizeof(restartJournal);
 restartWriteStatus315=restartJournalWriteFailed315?"PREFERENCES_SHORT_WRITE":"ACCEPTED";
 if(!restartJournalWriteFailed315)restartJournalDirty=false;
}
static uint32_t savedFailures=0;
struct BootRecord {uint32_t id;uint8_t cause;uint8_t previous_clean;uint16_t reserved;};
static BootRecord bootHistory[8]{};
static uint8_t bootHistoryCount=0,bootHistoryHead=0;
struct JournalEntry {uint32_t boot_id;uint32_t utc_epoch;char code[28];uint16_t repeats;uint16_t reserved;};
struct JournalStore {uint32_t magic;uint8_t count;uint8_t head;uint16_t reserved;JournalEntry entries[8];};
static constexpr uint32_t JOURNAL_MAGIC=0xC1E10505UL;
static JournalStore journal{JOURNAL_MAGIC,0,0,0,{}};
static bool journalDirty=false,journalHasFlushed=false;
static JournalStore acceptedJournal314{};
static bool acceptedJournalKnown314=false;
static uint32_t journalLastFlush=0;
static void flushJournal(){
 if(!journalDirty || !cielo96::diag::shouldFlush(millis(),journalLastFlush,journalHasFlushed))return;
 if(diagPressureDeferred && uint32_t(millis()-journalLastFlush)<cielo96::health314::diagnosticRetryMs(true))return;
 if(curveSaveInProgress||nvsPreserveCurveHeadroom()||!nvsOptionalHeadroom(16)){
  diagPressureDeferred=true;
  diagWritesSkippedForSpace++;journalLastFlush=millis();journalHasFlushed=true;
  return; // RAM journal stays dirty; retry at most every five minutes.
 }
 journalHasFlushed=true;journalLastFlush=millis(); // Respetar límite incluso si NVS falla.
 diagPressureDeferred=false;
 const bool alreadyAccepted=acceptedJournalKnown314&&memcmp(&journal,&acceptedJournal314,sizeof(journal))==0;
 if(alreadyAccepted)++diagBlobAvoided;
 if(alreadyAccepted||trackedJournalWrite("diag_journal",&journal,sizeof(journal),diagnosticWrites)==sizeof(journal)){
  acceptedJournal314=journal;acceptedJournalKnown314=true;
  // Keep dirty on counter write failure; the two legacy keys are independent.
  if(prefs.getUInt("fault_count",0)==savedFailures||prefs.putUInt("fault_count",savedFailures)==sizeof(uint32_t))journalDirty=false;
 }
}

static uint32_t latencyHistory[2][32]{},latencyCount[2]{};
static cielo96::r315::LatencyClass stableLatency315[3]; // PV OFF, PV RGB, CH Apply
static bool bootTakeover315=false;
static cielo96::r315::NightPlan bootNightPlan315=cielo96::r315::NightPlan::NotApplicable;
static bool bootNightPlanResolved315=false;
static uint32_t latencyP95(uint8_t device){
 const uint32_t n=latencyCount[device]<32?latencyCount[device]:32;
 if(!n)return 0;
 uint32_t sorted[32]{};
 for(uint32_t i=0;i<n;i++)sorted[i]=latencyHistory[device][i];
 for(uint32_t i=1;i<n;i++){
  uint32_t key=sorted[i];int j=int(i)-1;
  while(j>=0&&sorted[j]>key){sorted[j+1]=sorted[j];--j;}sorted[j+1]=key;
 }
 return sorted[(95*n+99)/100-1];
}
static uint32_t wifiDisconnects=0;
static uint32_t wifiRetryDelayMs=30000UL;
static wl_status_t lastWifiStatus=WL_IDLE_STATUS;
static bool connectionStarted=false;
static bool apRecoveryAlways=true; // Rescue AP remains available while STA is connected.
static String otaRunningPartition,otaNextPartition;
static uint32_t lastEventId=0;
static constexpr int EVENT_MAX=36;
struct Event{uint64_t elapsed;char label[28];char detail[82];};
static Event events[EVENT_MAX];static int eventCount=0,eventHead=0;
static cielo96::evidence::OperationalHistory operationalHistory;

static void persistCritical(const char* name,const String& detail){
 (void)detail; // Importante: NUNCA persistir SSID, claves, IP ni detalles arbitrarios.
 if(!cielo96::diag::importantEvent(name))return;
 savedFailures++;
 JournalEntry& latest=journal.entries[(journal.head+7)%8];
 if(journal.count && latest.boot_id==previousBootCount+1 &&
    strncmp(latest.code,name,sizeof(latest.code))==0){
  if(latest.repeats<65535)latest.repeats++;
 }else{
  JournalEntry& e=journal.entries[journal.head];e=JournalEntry{};
  e.boot_id=previousBootCount+1;
  time_t t=time(nullptr);e.utc_epoch=clockEvidenceTrusted()?(uint32_t)t:0;
  snprintf(e.code,sizeof(e.code),"%s",name);e.repeats=1;
  journal.head=(journal.head+1)%8;
  if(journal.count<8)journal.count++;
 }
 journalDirty=true;flushJournal();
}
static void record(const char*name,const String& detail){
 const uint64_t eventUptime=uptimeMillis64();
 operationalHistory.capture(name,eventUptime,clockEvidenceTrusted()?uint32_t(time(nullptr)):0);
  if(offSummary314.capture(name,eventUptime))return; // routine OFF telemetry remains in counters, not event ring
  if(cielo96::diag::importantEvent(name)||strstr(name,"FALLO")||strstr(name,"ERROR")||strstr(name,"BLOQUEADO")||strstr(name,"AGOTADO")||!strcmp(name,"SALUD_TENDENCIA"))incidents314.capture(name,eventUptime);
 Event&e=events[eventHead];e.elapsed=eventUptime;
 snprintf(e.label,sizeof(e.label),"%s",name);
 snprintf(e.detail,sizeof(e.detail),"%s",detail.c_str());
 eventHead=(eventHead+1)%EVENT_MAX;if(eventCount<EVENT_MAX)eventCount++;lastEventId++;
 Serial.printf("CIELO EVENT %s %s\n",name,detail.c_str());
 if(cielo96::diag::importantEvent(name))persistCritical(name,detail);
}
static String jsonQuote(const String& s){
 String r="\"";for(size_t i=0;i<s.length();i++){
 char c=s[i];if(c=='"'||c=='\\'){r+='\\';r+=c;}else if(c=='\n')r+="\\n";
 else if((unsigned char)c<32)r+=' ';else r+=c;
 }return r+'"';
}
static void jsonSend(int code,const String& s){++httpCount;srv.sendHeader("Cache-Control","no-store, no-cache, must-revalidate");srv.send(code,"application/json; charset=utf-8",s);}
static void fail(int code,const char*msg){jsonSend(code,String("{\"ok\":false,\"error\":")+jsonQuote(msg)+"}");}
static void ok(){jsonSend(200,"{\"ok\":true}");}
static bool timeOK(){return time(nullptr)>1700000000L;}
static bool clockEvidenceTrusted(){return cielo96::clock_evidence::trusted_this_boot(
 ntpSyncedThisBoot.load(),phoneSyncedThisBoot,uint32_t(time(nullptr))) ||
 (rtcClockContinuityTrusted && timeOK());}
static void profileStateSample314();
static void healthSample314(uint32_t heap,uint32_t largest);
static void cieloTrendTick(){
 if(!cieloAlwaysOn || !clockEvidenceTrusted())return;
 uint32_t now=millis();
 if(cieloTrendLast && now-cieloTrendLast<900000UL)return;
 cieloTrendLast=now;
 auto &t=cieloTrend[cieloTrendHead];t.epoch=uint32_t(time(nullptr));
 t.pv=cieloPvConfirmed;t.ch=cieloChConfirmed;
 t.pvErrors=devices[0].errors;t.chErrors=devices[1].errors;
 t.heap=heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
 const uint32_t largestNow=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
 if(largestNow<largestHeapBlockMin15m)largestHeapBlockMin15m=largestNow;
 largestHeapBlockSamples15m++;
 cieloTrendHead=(cieloTrendHead+1)%96;
 if(cieloTrendCount<96)cieloTrendCount++;
 time_t ep=time(nullptr);struct tm local{};localtime_r(&ep,&local);
 const uint32_t dayKey=uint32_t(local.tm_year+1900)*1000UL+uint32_t(local.tm_yday);
 if(cielo96::history315::validDay(dayKey)&&t.heap&&(!dailyHistory314.count()||dayKey>=dailyHistory314.oldest(dailyHistory314.count()-1).day_key)){
  dailyHistory314.sample(dayKey,cieloPvConfirmed-lastDailyPv,cieloChConfirmed-lastDailyCh,
    devices[0].errors-lastDailyPvErr,devices[1].errors-lastDailyChErr,t.heap);
  historyStore315.dirty=true;
 }else ++historyRejectedSamples315;
 lastDailyPv=cieloPvConfirmed;lastDailyCh=cieloChConfirmed;
 lastDailyPvErr=devices[0].errors;lastDailyChErr=devices[1].errors;
 profileStateSample314();
 healthSample314(t.heap,largestNow);
}
static int minuteOfDay(){time_t t=time(nullptr);struct tm x{};localtime_r(&t,&x);return x.tm_hour*60+x.tm_min;}
static String dateTimeAt(time_t t){
 if(t<=1700000000L)return "Hora pendiente NTP";
 struct tm x{};localtime_r(&t,&x);
 char b[32];snprintf(b,sizeof(b),"%02d/%02d/%04d %02d:%02d:%02d",x.tm_mday,x.tm_mon+1,x.tm_year+1900,x.tm_hour,x.tm_min,x.tm_sec);
 return b;
}
static String dateTime(){return dateTimeAt(time(nullptr));}
static String pointsPv(){String s;s.reserve(profile.pvCount*25);
 for(unsigned i=0;i<profile.pvCount;i++){const auto&p=profile.pv[i];if(i)s+=';';
 s+=String(p.minute)+','+String(p.r)+','+String(p.g)+','+String(p.b)+','+String(p.brightness);
 }return s;
}
static String pointsCh(){String s;s.reserve(profile.chCount*20);
 for(unsigned i=0;i<profile.chCount;i++){const auto&p=profile.ch[i];if(i)s+=';';
 s+=String(p.minute)+','+String(p.r)+','+String(p.g)+','+String(p.b);
 }return s;
}
static cielo::PvValue programPv(){return timeOK()?(cielo96::smooth317::pv(profile.pv,profile.pvCount,secondOfDay())):cielo::PvValue{0,0,0,0};}
static cielo::ChiValue programCh(){return timeOK()?(cielo96::smooth317::ch(profile.ch,profile.chCount,secondOfDay())):cielo::ChiValue{0,0,0};}

static cielo96::worklight::Levels programLevels(){return {programPv(),programCh()};}
static cielo::PvValue desiredPv(){return workLight.output(millis(),programLevels()).pv;}
static cielo::ChiValue desiredCh(){return workLight.output(millis(),programLevels()).ch;}

static void loadProfile(){
 profile=cielo96::ProfileImage{};
 profile.pvCount=cielo::pezverde_count;profile.chCount=cielo::chihiros_count;
 memcpy(profile.pv,cielo::pezverde,sizeof(cielo::pezverde));
 memcpy(profile.ch,cielo::chihiros,sizeof(cielo::chihiros));
 cielo96::profileSeal(profile);
 cielo96::ProfileImage a{},b{};
 bool va=false,vb=false,loaded=false;
 if(prefs.getBytesLength("curvesA")==sizeof(a)){
  prefs.getBytes("curvesA",&a,sizeof(a));va=cielo96::curves::curveValid(a);
 }
 if(prefs.getBytesLength("curvesB")==sizeof(b)){
  prefs.getBytes("curvesB",&b,sizeof(b));vb=cielo96::curves::curveValid(b);
 }
 const cielo96::ProfileImage* legacy=cielo96::curves::newestValid(va?&a:nullptr,vb?&b:nullptr);
 if(legacy){
  profile=*legacy;loaded=true;loadedCurveBackend="NVS_LEGACY";
  record("CURVAS_NVS_OK",String("NVS generacion=")+String(profile.generation));
 }
 const uint32_t nvsDelta=a.generation-b.generation;
 const bool legacyConflict=va&&vb&&((!nvsDelta&&memcmp(&a,&b,sizeof(a))!=0)||nvsDelta==0x80000000UL);
 if(legacyConflict){curveFs.block("NVS_GENERATION_CONFLICT");record("CURVAS_NVS_CONFLICTO","Guardado bloqueado; ambas copias conservadas");}
 // Prefer a validated filesystem snapshot, while retaining both NVS slots.
 cielo96::ProfileImage file{};
 const bool fileValid=curveFs.newest(file);
 bool conflict=legacyConflict;
 if(fileValid){
  const uint32_t delta=file.generation-profile.generation;
  conflict=conflict||(loaded && ((delta==0&&memcmp(&file,&profile,sizeof(file))!=0)||delta==0x80000000UL));
  if(conflict){
   curveFs.block("NVS_FS_GENERATION_CONFLICT");
   record("CURVAS_FS_CONFLICTO","Misma generacion con bytes distintos o rango ambiguo; guardado bloqueado");
  }else if(!loaded || (!delta || cielo96::profilefs::newerGeneration(file.generation,profile.generation))){
   profile=file;loaded=true;loadedCurveBackend=curveFs.backend();
   record("CURVAS_FS_OK",String(curveFs.backend())+" generacion="+String(profile.generation));
  }
 }
 // Never automatically republish an older backup over a known newer profile.
 profileFallbackSuspected=cielo96::r313::olderThanKnown(profile.generation,knownProfileGeneration)||
  (!fileValid&&loaded&&strcmp(loadedCurveBackend,"NVS_LEGACY")==0&&!curveFs.ready()&&!curveFs.allowNvsWrites());
 if(profileFallbackSuspected)record("CURVA_RECUPERADA_ANTIGUA","Perfil de respaldo; comprobar generacion y exportacion antes de guardar");
 // First migration copies the exact generation/bytes, without an NVS marker.
 // A cut leaves NVS untouched; unpublished stages are preserved and skipped.
 if(loaded && !conflict && !profileFallbackSuspected && curveFs.isLittlefs() && curveFs.ready() &&
    strcmp(loadedCurveBackend,"NVS_LEGACY")==0){
  if(curveFs.migrate(profile)){
   loadedCurveBackend=curveFs.backend();
   record("CURVAS_LFS_MIGRADA",String("NVS conservada; generacion=")+String(profile.generation));
  }else record("CURVAS_LFS_PENDIENTE",curveFs.error());
 }
 if(!loaded){
  bool corrupt=prefs.getBytesLength("curvesA")!=0 || prefs.getBytesLength("curvesB")!=0;
  profileRecovery=corrupt;
  record(corrupt?"CURVA_ERROR":"CURVAS_INICIALES",
    corrupt?"NVS invalida; Natural v4 en RAM":"Primera inicializacion; Natural v4 sin copia anterior");
 }
}
struct CurveNvsStore {
 static constexpr int Ok=ESP_OK,NoSpace=ESP_ERR_NVS_NOT_ENOUGH_SPACE;
 static constexpr int Unsafe=ESP_ERR_INVALID_STATE,Corrupt=ESP_ERR_INVALID_CRC;
 nvs_handle_t handle;
 explicit CurveNvsStore(nvs_handle_t h):handle(h){}
 int write(const char*key,const cielo96::ProfileImage& value){++curveNvsSetAttempts;return nvs_set_blob(handle,key,&value,sizeof(value));}
 int erase(const char*key){return nvs_erase_key(handle,key);}
 int commit(){return nvs_commit(handle);}
 int read(const char*key,cielo96::ProfileImage& value){
  nvs_handle_t verify=0;esp_err_t err=nvs_open("cielo96",NVS_READONLY,&verify);
  if(err!=ESP_OK)return err;
  size_t bytes=sizeof(value);err=nvs_get_blob(verify,key,&value,&bytes);nvs_close(verify);
  return err==ESP_OK&&bytes!=sizeof(value)?ESP_ERR_INVALID_SIZE:err;
 }
};
static String curveNvsSlotsJson(){
 String j="[";CurveNvsStore reader(0);static cielo96::ProfileImage scratch{};
 for(unsigned i=0;i<2;i++){
  const char* key=i?"curvesB":"curvesA";scratch=cielo96::ProfileImage{};
  const int err=reader.read(key,scratch);const bool valid=err==ESP_OK&&cielo96::curves::curveValid(scratch);
  if(i)j+=',';
  j+="{\"slot\":"+jsonQuote(key)+",\"read_error\":"+String(err)+",\"valid\":"+String(valid?"true":"false");
  if(valid){j+=",\"generation\":"+String(scratch.generation);j+=",\"matches_active\":"+String(memcmp(&scratch,&profile,sizeof(profile))==0?"true":"false");}
  j+="}";
 }return j+"]";
}
static bool saveProfile(const cielo96::ProfileImage& candidate){
 using cielo96::nvssafe::Failure;
 curveSaveInProgress=true;
 lastCurveNvsFailure=Failure::None;lastCurveNvsErr=ESP_OK;lastCurveTransaction={};
 lastCurveNvsStage="validacion";
 lastCurveNvsWritten=0;lastCurveNvsRequested=sizeof(candidate);
 lastCurveNvsMinRequired=cielo96::nvssafe::minimumFreeEntries(sizeof(candidate));
 lastCurveNvsFreeBefore=0;
 auto failure=[&](Failure reason,const char*stage,esp_err_t err)->bool{
  lastCurveNvsFailure=reason;lastCurveNvsStage=stage;lastCurveNvsErr=err;
  curveNvsFailedAttempts++;
  if(strncmp(stage,"SPIFFS",6)==0||strncmp(stage,"FS_",3)==0){
   if(curveFs.published()||curveFs.uncertain())lastBackupError="Guardado no confirmado. Descarga el Informe Maestro antes de repetir.";
   else if(strcmp(curveFs.error(),"EXISTING_SLOT_UNREADABLE")==0)
    lastBackupError="No se puede leer una copia guardada. Se detuvo el guardado para proteger tus curvas.";
   else if(strcmp(curveFs.error(),"ACTIVE_RECHECK_FAILED")==0)
    lastBackupError="No se pudo verificar la curva activa. No se ha sustituido.";
   else if(strcmp(curveFs.error(),"CANDIDATE_NOT_NEWER")==0)
    lastBackupError="El almacenamiento tiene una version igual o mas reciente. Revisa el Informe Maestro antes de guardar.";
   else if(strcmp(curveFs.error(),"STAGING_LIMIT_REACHED")==0)
    lastBackupError="Hay temporales conservados que necesitan revision. Perfil anterior protegido; descarga el Informe Maestro.";
   else if(strcmp(curveFs.error(),"SPACE_HEADROOM_LOW")==0)
    lastBackupError="No hay margen de espacio suficiente en LittleFS. Perfil anterior conservado.";
   else lastBackupError="No se pudo completar el guardado. La copia anterior sigue disponible.";
  }else if(lastCurveTransaction.writeMayHavePersisted)
   lastBackupError="Guardado NVS no confirmado. Descarga el Informe Maestro antes de repetir.";
  else if(err==ESP_ERR_NVS_NOT_ENOUGH_SPACE && !curveFs.ready())
   lastBackupError="No hay espacio NVS suficiente y el filesystem no esta disponible. Perfil activo conservado; revisa el Informe Maestro.";
  else lastBackupError=String(cielo96::nvssafe::message(reason));
  // El fallo se conserva en RAM, sin escribir un journal NVS durante
  // la misma transaccion que acaba de fallar.
  record("CURVA_ERROR",lastBackupError);
  curveSaveInProgress=false;
  return false;
 };
 if(!cielo96::curves::curveValid(candidate))
  return failure(Failure::InvalidProfile,"validacion",ESP_ERR_INVALID_ARG);
 // RECOVERY3.5: profiles are stored in dual snapshots on the already
 // reserved SPIFFS partition. FS saves preserve both legacy NVS slots.
 // An unmountable nonempty filesystem stays untouched. The NVS fallback
 // can reclaim ONLY a verified redundant older slot after SDK NoSpace.
 if(curveFs.ready()){
  lastCurveNvsStage="FS_PREPARAR";
  lastCurveNvsSlot=curveFs.backend();
  const uint32_t fsBytesBefore=curveFs.little.bytesWritten();
  if(!curveFs.save(candidate)){
   lastCurveNvsSlot=curveFs.slot();
   return failure(Failure::WriteFailed,"FS_WRITE",ESP_FAIL);
  }
  static cielo96::ProfileImage fsVerified{};
  if(!curveFs.newest(fsVerified) || memcmp(&fsVerified,&candidate,sizeof(candidate))!=0)
   return failure(Failure::VerificationFailed,"FS_VERIFY",ESP_ERR_INVALID_CRC);
  lastCurveNvsSlot=curveFs.slot();
  lastCurveNvsWritten=curveFs.isLittlefs()?curveFs.little.bytesWritten()-fsBytesBefore:sizeof(candidate);
  lastCurveNvsStage="FS_VERIFICADO";
  lastCurveNvsErr=ESP_OK;
  profile=candidate;profileRecovery=false;loadedCurveBackend=curveFs.backend();
  lastBackupError="ninguno";curveSaveInProgress=false;
  record("CURVA_GUARDADA_FS",String("generacion=")+String(profile.generation));
  return true;
 }
 if(!curveFs.allowNvsWrites())
  return failure(Failure::WriteFailed,"FS_NO_FALLBACK",ESP_ERR_INVALID_STATE);
 // Leer ambos slots antes de elegir. Nunca sobrescribir la unica copia valida.
 // Reutilizar un unico buffer estatico: no apilar tres perfiles de ~1 KB
 // sobre la pila de 16 KB del servidor HTTP/loop.
 static cielo96::ProfileImage scratch{};
 scratch=cielo96::ProfileImage{};
 CurveNvsStore reader(0);
 const int readA=reader.read("curvesA",scratch);
 if(readA!=ESP_OK&&readA!=ESP_ERR_NVS_NOT_FOUND&&readA!=ESP_ERR_INVALID_SIZE)
  return failure(Failure::ReadFailed,"leer_slot_A",readA);
 const bool va=readA==ESP_OK&&cielo96::curves::curveValid(scratch);
 const uint32_t genA=va?scratch.generation:0;
 scratch=cielo96::ProfileImage{};
 const int readB=reader.read("curvesB",scratch);
 if(readB!=ESP_OK&&readB!=ESP_ERR_NVS_NOT_FOUND&&readB!=ESP_ERR_INVALID_SIZE)
  return failure(Failure::ReadFailed,"leer_slot_B",readB);
 const bool vb=readB==ESP_OK&&cielo96::curves::curveValid(scratch);
 const uint32_t genB=vb?scratch.generation:0;
 if(!va&&!vb&&profile.generation!=0)
  return failure(Failure::ActiveMismatch,"localizar_activo",ESP_ERR_INVALID_STATE);
 const char*key=cielo96::nvssafe::target(va,genA,vb,genB);
 lastCurveNvsSlot=key;
 if(!cielo96::nvssafe::targetPreservesOnlyCopy(va,vb,key))
  return failure(Failure::InvalidProfile,"seleccion_slot",ESP_ERR_INVALID_STATE);
 nvs_stats_t stats{};
 lastCurveNvsStage="preflight";
 lastCurveNvsStatsErr=nvs_get_stats("nvs",&stats);
 if(lastCurveNvsStatsErr!=ESP_OK)
  return failure(Failure::StatsUnavailable,"preflight",lastCurveNvsStatsErr);
 lastCurveNvsFreeBefore=stats.free_entries;
 if(cielo96::nvssafe::definitelyTooLittleSpace(stats.free_entries,sizeof(candidate)) && !(va&&vb))
  return failure(Failure::InsufficientEntries,"preflight",ESP_ERR_NVS_NOT_ENOUGH_SPACE);
 // Reclamation is limited to the verified redundant profile, and only after
 // the SDK actually reports lack of space. The current slot stays intact.
 nvs_handle_t handle=0;
 esp_err_t err=nvs_open("cielo96",NVS_READWRITE,&handle);
 if(err!=ESP_OK)return failure(Failure::OpenFailed,"abrir",err);
 CurveNvsStore store(handle);
 const char*survivor=(va||vb)?(key[6]=='A'?"curvesB":"curvesA"):nullptr;
 lastCurveTransaction=cielo96::profiletxn::save(store,key,survivor,profile,candidate,va&&vb);
 nvs_close(handle);
 lastCurveNvsWritten=lastCurveTransaction.writeAccepted?sizeof(candidate):0;
 if(!lastCurveTransaction.verified)
  return failure(lastCurveTransaction.failure,lastCurveTransaction.stage,lastCurveTransaction.error);
 // RAM only changes after successful commit + byte-for-byte validation.
 profile=candidate;profileRecovery=false;loadedCurveBackend="NVS_LEGACY";
 lastBackupError="ninguno";lastCurveNvsStage="correcto";lastCurveNvsErr=ESP_OK;
 curveSaveInProgress=false;
 record("CURVA_GUARDADA",String("generacion=")+String(profile.generation));
 return true;
}
static bool positiveInt(const String&s,unsigned& n){
 if(!s.length())return false;
 uint32_t x=0;
 for(size_t i=0;i<s.length();i++){char c=s[i];if(c<'0'||c>'9')return false;x=x*10+(c-'0');if(x>1440)return false;}
 n=x;return true;
}
static bool parseBoundedUInt(const String&s,unsigned&n,unsigned maxValue){
 if(s.isEmpty()||s.length()>8)return false;
 uint32_t x=0;
 for(size_t i=0;i<s.length();i++){
  char ch=s[i];if(ch<'0'||ch>'9')return false;
  x=x*10+(ch-'0');if(x>maxValue)return false;
 }
 n=x;return true;
}
static bool parsePoints(const String&serialized,bool isPv,cielo96::ProfileImage&out){
 if(serialized.isEmpty() || serialized.length()>1700)return false;
 unsigned cols=isPv?5:4,count=0;
 size_t start=0;
 while(start<serialized.length()){
  size_t end=serialized.indexOf(';',start);if(end==size_t(-1))end=serialized.length();
  if(end==start||count>=64)return false;
  String line=serialized.substring(start,end);unsigned nums[5]{};size_t b=0;
  for(unsigned k=0;k<cols;k++){
   size_t e=line.indexOf(',',b);if(e==size_t(-1))e=line.length();
   if(k<cols-1 && e==line.length())return false;
   if(k==cols-1 && e!=line.length())return false;
   if(!positiveInt(line.substring(b,e),nums[k]))return false;
   b=e+1;
  }
  if(nums[0]>1440)return false;
  for(unsigned k=1;k<cols;k++)if(nums[k]>(isPv?(k==4?100:255):100))return false;
  if(isPv)out.pv[count]={(uint16_t)nums[0],(uint8_t)nums[1],(uint8_t)nums[2],(uint8_t)nums[3],(uint8_t)nums[4]};
  else out.ch[count]={(uint16_t)nums[0],(uint8_t)nums[1],(uint8_t)nums[2],(uint8_t)nums[3]};
  count++;start=end+1;
 }
 if(isPv)out.pvCount=count;else out.chCount=count;
 if(isPv){
  return cielo::valid(out.pv,count) && out.pv[count-1].minute==1440
         && out.pv[count-1].brightness==0;
 }
 return cielo::valid(out.ch,count) && out.ch[count-1].minute==1440
        && out.ch[count-1].r==0 && out.ch[count-1].g==0 && out.ch[count-1].b==0;
}
static bool uint32Strict(const String& s,uint32_t &v){
 if(!s.length()||s.length()>10)return false;
 uint64_t n=0;
 for(size_t i=0;i<s.length();i++){
  if(s[i]<'0'||s[i]>'9')return false;
  n=n*10+(s[i]-'0');if(n>0xffffffffULL)return false;
 }
 v=(uint32_t)n;return true;
}
static void saveBothCurves(){
 lastCurveRequestUnchanged=false;
 if(srv.arg("schema_version")!="2")return fail(400,"Formato incompatible: se requiere schema_version=2");
 uint32_t expected=0;
 if(!uint32Strict(srv.arg("generation"),expected))return fail(400,"Generacion no valida");
 if(!cielo96::curves::expectedGeneration(profile.generation,expected))
  return fail(409,"El perfil ha cambiado en ATOM: recarga antes de guardar");
 const String pv=srv.arg("pv"),ch=srv.arg("ch"),tag=srv.arg("checksum");
 if(pv.isEmpty()||ch.isEmpty()||pv.length()>1700||ch.length()>1700||tag.length()!=8)
  return fail(400,"Curva incompleta o supera limites");
 char digest[9];snprintf(digest,sizeof(digest),"%08lx",(unsigned long)cielo96::curves::wireHash(
    pv.c_str(),pv.length(),ch.c_str(),ch.length()));
 if(!tag.equalsIgnoreCase(digest))return fail(400,"Integridad del perfil incorrecta: nada guardado");
 cielo96::ProfileImage candidate=profile;
 if(!parsePoints(pv,true,candidate)||!parsePoints(ch,false,candidate))
  return fail(400,"Una curva contiene puntos incorrectos: nada guardado");
 candidate.generation=profile.generation+1;
 cielo96::profileSeal(candidate);
 if(!cielo96::curves::curveValid(candidate))return fail(400,"Perfil completo no valido");
 const bool persisted=strcmp(loadedCurveBackend,"NVS_LEGACY")==0||strcmp(loadedCurveBackend,"SPIFFS_AB")==0||strcmp(loadedCurveBackend,"LITTLEFS_AB")==0;
 const bool uncertain=(lastCurveTransaction.writeMayHavePersisted&&!lastCurveTransaction.verified)||
  curveFs.uncertain()||(curveFs.published()&&lastCurveNvsFailure!=cielo96::nvssafe::Failure::None);
 if(cielo96::storage::canSkipSave(profile,candidate,persisted&&!profileRecovery,uncertain)){
  ++curveUnchangedSavesSkipped;lastCurveRequestUnchanged=true;lastBackupError="ninguno";
  return jsonSend(200,String("{\"ok\":true,\"unchanged\":true,\"generation\":")+String(profile.generation)+
   ",\"pv\":"+String(profile.pvCount)+",\"chi\":"+String(profile.chCount)+"}");
 }
 if(!saveProfile(candidate)){
  const bool space=lastCurveNvsFailure==cielo96::nvssafe::Failure::InsufficientEntries||
   lastCurveNvsErr==ESP_ERR_NVS_NOT_ENOUGH_SPACE;
  String response="{\"ok\":false,\"error\":"+jsonQuote(lastBackupError);
  response+=",\"nvs_error_code\":"+String((int)lastCurveNvsErr);
  response+=",\"nvs_error_name\":"+jsonQuote(esp_err_to_name(lastCurveNvsErr));
  response+=",\"nvs_stage\":"+jsonQuote(lastCurveNvsStage);
  response+=",\"previous_profile_preserved\":true";
  response+=",\"write_may_have_persisted\":"+String((curveFs.uncertain()||curveFs.published()||lastCurveTransaction.writeMayHavePersisted)?"true":"false")+"}";
  return jsonSend(space?507:500,response);
 }
 lastPvDesired=false;lastChDesired=false;
 record("PERFIL_ATOMICO_GUARDADO",String("PV=")+String(profile.pvCount)+" CH="+String(profile.chCount)+" gen="+String(profile.generation));
 jsonSend(200,String("{\"ok\":true,\"generation\":")+String(profile.generation)+",\"pv\":"+String(profile.pvCount)+",\"chi\":"+String(profile.chCount)+"}");
}
static String cadenceJson(){
 String j="{\"interval_ms\":"+String(activeCadenceMs());
 j+=",\"adaptive_policy\":\"SECOND_TARGET_10_15_30S\",\"evaluation_ms\":1000,\"change_gap_target_ms\":7500";
 j+=",\"adaptive_accelerated\":"+String(smoothGate317.accelerated&&!smoothManual30?"true":"false");
 j+=",\"trial_active\":"+String(cadenceTrial15?"true":"false");
 j+=",\"trial_remaining_sec\":"+String(cadenceTrial15?(uint32_t)(cadenceEndsAt-millis())/1000UL:0);
 j+=",\"ticks_15s\":"+String(cadenceTicks15)+",\"ticks_30s\":"+String(cadenceTicks30);
 j+=",\"skipped_busy\":"+String(cadenceSkippedBusy)+",\"automatic_fallbacks\":"+String(cadenceFallbacks);
 j+=",\"busy_counter_definition\":\"skipped_busy is a legacy count of busy checkpoints, not skipped curve updates\"";
 j+=",\"due_ticks\":"+String(cadenceDiagnostics.due);
 j+=",\"busy_inflight_ticks\":"+String(cadenceDiagnostics.busy);
 j+=",\"pending_only_ticks\":"+String(cadenceDiagnostics.pendingOnly);
 j+=",\"long_phase_ticks\":"+String(cadenceDiagnostics.longPhase);
 j+=",\"evaluated_ticks\":"+String(cadenceDiagnostics.evaluated);
 j+=",\"off_priority_ticks\":"+String(cadenceDiagnostics.offPriority);
 j+=",\"invalid_clock_ticks\":"+String(cadenceDiagnostics.invalidClock);
 j+=",\"inhibited_ticks\":"+String(cadenceDiagnostics.inhibited);
 j+=",\"fallback_reason\":"+jsonQuote(cadenceFallbackReason)+",\"optically_verified\":false}";
 return j;
}
static void cadenceSet(){
 if(srv.arg("mode")=="auto"){
  if(otaBusy||otaTxn.phase!=OtaPhase::Idle)return fail(423,"OTA activa");
  cadenceTrial15=false;smoothManual30=false;smoothGate317=cielo96::smooth317::Gate{};
  cadenceFallbackReason="Adaptativo: 120s de salud antes de acelerar";
  return jsonSend(200,cadenceJson());
 }
 if(srv.arg("mode")=="30"){
  cadenceTrial15=false;smoothManual30=true;cadenceFallbackReason="Restaurado manualmente a 30 s";
  lastScheduleAt=millis()-30000UL;
  record("CADENCIA_30S","Ensayo de 15s detenido");return jsonSend(200,cadenceJson());
 }
 if(srv.arg("mode")!="15"||srv.arg("confirm")!="ENSAYO_SUPERVISADO_15S")
  return fail(403,"Activacion de ensayo supervisado requerida");
 if(!bleReady||!timeOK()||!cielo96::curves::curveValid(profile)||!wifiCoexistReady()||otaTxn.phase!=OtaPhase::Idle||!currentBootMarkedHealthy||(!cieloPvRun&&!cieloChRun))
  return fail(423,"Reloj, Bluetooth, OTA o arranque no preparados para 15 s");
 const auto snap=cielo96::ble_worker_snapshot();
 if(!cielo96::curves::secondsModeSafe(true,!cieloWatchdogTripped&&snap.heartbeat_age_ms<5000UL,true,
       queue.busy()||cielo96::ble_request_queue_depth()>0,heap_caps_get_free_size(MALLOC_CAP_INTERNAL),0))
  return fail(423,"Memoria o Bluetooth insuficientes para 15 s");
 cadenceTrial15=true;smoothManual30=false;cadenceEndsAt=millis()+1200000UL;
 cadenceStartBleErrors=bleResultErrors;cadenceFallbackReason="Sin errores; ensayo 20 minutos";
 lastScheduleAt=millis()-30000UL;lastPvDesired=false;lastChDesired=false;
 record("CADENCIA_15S","Prueba limitada a 20 minutos, regreso automatico a 30s");
 jsonSend(200,cadenceJson());
}
static bool bleCommunicationRecent(uint8_t device){
 const auto link=cielo96::ble_link_status(device);
 const uint32_t last=device?cieloLastSuccessfulChAt:cieloLastSuccessfulPvAt;
 const uint32_t errors=device?cieloChConsecutiveFailures:(cieloPvConsecutiveFailures+pvOffFailures);
 return cielo96::presence::recent(link.connected||link.idle_released,last,millis(),errors);
}
static bool pvWaitingOffCheck(){
 const auto link=cielo96::ble_link_status(0);
 return cieloPvRun && pvControlDesired && pvOffObligation && !pvDisconnectInterlock &&
  !cieloWatchdogTripped && !bleRecoveryBootPvSafe && bleReady &&
  cielo96::ble_worker_snapshot().heartbeat_age_ms<15000UL &&
  cielo96::presence::plannedOff(link.connected,pvSafety==PvSafetyState::OffGattOk,
   pvOffLastGatt,cieloLastSuccessfulPvAt,millis(),cieloPvConsecutiveFailures+pvOffFailures);
}
static String cieloModeJson(){
 String j="{\"pez_verde_active\":"+String(cieloPvRun?"true":"false");
 j+=",\"chihiros_active\":"+String(cieloChRun?"true":"false");
 j+=",\"chihiros_owns_light\":"+String(cieloChWasDriven?"true":"false");
 j+=",\"return_pending\":"+String(cieloChReturnPending||cieloChAwaitResponse?"true":"false");
 j+=",\"return_reason\":"+jsonQuote(cieloReturnReason);
 j+=",\"pv_sent\":"+String(cieloPvOrders)+",\"pv_gatt_ok\":"+String(cieloPvConfirmed);
 j+=",\"ch_sent\":"+String(cieloChOrders)+",\"ch_gatt_ok\":"+String(cieloChConfirmed);
 j+=",\"return_ok\":"+String(cieloReturnOk)+",\"return_failed\":"+String(cieloReturnFailed);
 j+=",\"safety_fallbacks\":"+String(cieloFallbacks);
 j+=",\"pv_consecutive_errors\":"+String(cieloPvConsecutiveFailures);
 j+=",\"pv_safety_state\":"+jsonQuote(pvSafetyName());
 j+=",\"pv_off_obligation\":"+String(pvOffObligation?"true":"false");
 j+=",\"pv_control_requested\":"+String(pvControlDesired?"true":"false");
 j+=",\"pv_off_attempts\":"+String(pvOffAttempts)+",\"pv_off_scheduled\":"+String(pvOffScheduled)+",\"pv_off_failures\":"+String(pvOffFailures);
 j+=",\"pv_off_last_gatt_ms\":"+String(pvOffLastGatt)+",\"pv_off_last_attempt_ms\":"+String(pvOffLastTry);
 j+=",\"pv_optically_confirmed\":false";
 j+=",\"pv_day_recovery_pending\":"+String(pvDayRecoveryPending?"true":"false");
 j+=",\"pv_disconnect_off_safety_episodes\":"+String(pvDisconnectOffSafetyEpisodes);
 j+=",\"isolated_ch_disconnects\":"+String(isolatedChDisconnects);
 j+=",\"pv_day_recovery_attempts\":"+String(pvDayRecoveryAttempts);
 j+=",\"pv_day_recovery_gatt_ok\":"+String(pvDayRecoveryGattOk);
 j+=",\"ch_consecutive_errors\":"+String(cieloChConsecutiveFailures);
 j+=",\"ch_safety_state\":"+jsonQuote(chSafetyName());
 j+=",\"started_at_ms\":"+String(cieloStartedAt);
 j+=",\"last_requested_scope\":\"LAST_NON_PRIORITY_RGB_SUBMISSION\"";
 const auto effectivePv=desiredPv();
 const bool forcedOff=pvOffObligation&&pvControlDesired;
 j+=",\"pv_effective_requested\":["+String(forcedOff?0:effectivePv.r)+","+String(forcedOff?0:effectivePv.g)+","+String(forcedOff?0:effectivePv.b)+","+String(forcedOff?0:effectivePv.brightness)+"]";
 j+=",\"pv_effective_requested_source\":"+jsonQuote(forcedOff?"POWER_OFF_PRIORITY":"CURRENT_CONTROL_TARGET");
 j+=",\"pv_last_requested\":["+String(prevPv.r)+","+String(prevPv.g)+","+String(prevPv.b)+","+String(prevPv.brightness)+"]";
 j+=",\"ch_last_requested\":["+String(prevCh.r)+","+String(prevCh.g)+","+String(prevCh.b)+"]";
 j+=",\"pv_last_requested_age_sec\":"+String(lastPvDesiredAt?(millis()-lastPvDesiredAt)/1000UL:0);
 j+=",\"ch_last_requested_age_sec\":"+String(lastChDesiredAt?(millis()-lastChDesiredAt)/1000UL:0);
 j+=",\"pv_last_gatt_age_sec\":"+(cieloLastSuccessfulPvAt?String((millis()-cieloLastSuccessfulPvAt)/1000UL):String("null"));
 j+=",\"ch_last_gatt_age_sec\":"+(cieloLastSuccessfulChAt?String((millis()-cieloLastSuccessfulChAt)/1000UL):String("null"));
 j+=",\"ch_window_now\":"+String(timeOK()?"true":"false");
 j+=",\"ch_reconnect_pending\":"+String((chReconnect.recovering||isolated315[1].waiting)?"true":"false");
 j+=",\"ch_reconnect_attempts\":"+String(chReconnect.attempts);
 j+=",\"ch_reconnect_episodes\":"+String(chReconnect.episodes);
 j+=",\"always_on\":"+String(cieloAlwaysOn?"true":"false");
 j+=",\"pv_link_idle_released\":"+String(cielo96::ble_link_status(0).idle_released?"true":"false");
 j+=",\"ch_link_idle_released\":"+String(cielo96::ble_link_status(1).idle_released?"true":"false");
 j+=",\"pv_link_connected\":"+String(cielo96::ble_link_status(0).connected?"true":"false");
 j+=",\"ch_link_connected\":"+String(cielo96::ble_link_status(1).connected?"true":"false");
 j+=",\"communication_fresh_limit_sec\":90";
 j+=",\"pv_waiting_off_check\":"+String(pvWaitingOffCheck()?"true":"false");
 j+=",\"pv_off_check_interval_sec\":300";
 j+=",\"pv_online_recent\":"+String(cieloPvRun&&bleCommunicationRecent(0)?"true":"false");
 j+=",\"ch_online_recent\":"+String(cieloChRun&&bleCommunicationRecent(1)?"true":"false");
 j+=",\"day_samples\":"+String(cieloDaySamples)+",\"night_samples\":"+String(cieloNightSamples);
 j+=",\"return_stored_after_reboot\":"+String(prefs.getBool("v4_ch_takeover",false)?"true":"false");
 j+=",\"note\":\"La recuperacion 0x03 requiere BLE operativo y energia del ATOM\"}";
 return j;
}
template<class Output> static void cieloTrendJson(Output& j){
 j+="{\"interval_min\":15,\"capacity\":96,\"samples\":"+String(cieloTrendCount);
 j+=",\"day_samples\":"+String(cieloDaySamples)+",\"night_samples\":"+String(cieloNightSamples);
 j+=",\"counter_scope\":\"SINCE_BOOT\",\"history_scope\":\"LAST_96_SAMPLES_RAM\",\"day_night_basis\":\"PROFILE_EXPECTED_EITHER_LAMP_NONZERO\"";
 j+=",\"history\":[";
 for(uint8_t n=0;n<cieloTrendCount;n++){
  const auto &v=cieloTrend[(cieloTrendHead+96-cieloTrendCount+n)%96];
  if(n)j+=",";
  j+="["+String(v.epoch)+","+String(v.pv)+","+String(v.ch)+","+String(v.pvErrors)+","+String(v.chErrors)+","+String(v.heap)+"]";
 }
 j+="],\"daily_30\":{\"scope\":\"LAST_30_OBSERVED_LOCAL_DAYS_CHECKPOINTED\",\"persisted\":"+String(historyStore315.generation?"true":"false");
 j+=",\"capacity_days\":30,\"last_7_days_max\":7,\"checkpoint_interval_ms\":21600000,\"boot_quiet_ms\":900000";
 j+=",\"rejected_samples_this_boot\":"+String(historyRejectedSamples315);
 j+=",\"checkpoint_epoch\":"+(historyStore315.epoch?String(historyStore315.epoch):String("null"));
 j+=",\"generation\":"+String(historyStore315.generation)+",\"status\":"+jsonQuote(historyStore315.status);
 j+=",\"dirty\":"+String(historyStore315.dirty?"true":"false")+",\"blocked\":"+String(historyStore315.blocked?"true":"false");
 j+=",\"attempts\":"+String(historyStore315.attempts)+",\"verified_saves\":"+String(historyStore315.saves);
 j+=",\"failures\":"+String(historyStore315.failures)+",\"deferrals\":"+String(historyStore315.deferrals)+",\"days\":[";
 const uint8_t count=dailyHistory314.count();
 for(uint8_t i=0;i<count;i++){
  if(i)j+=",";
  const auto&day=dailyHistory314.oldest(i);
  j+="["+String(day.day_key)+","+String(day.samples)+","+String(day.pv_ok)+","+
     String(day.ch_ok)+","+String(day.pv_errors)+","+String(day.ch_errors)+","+
     String(day.heap_min)+"]";
 }
 j+="]}}";
}
static bool lampControlCritical(uint8_t device);
static String wifiConfigJson(){
 using cielo96::wificfg::Origin;
 String j="{\"backend\":"+jsonQuote(wifiConfigSelection.origin==Origin::Atomic?"NVS_WIFI_AB":wifiConfigSelection.origin==Origin::Blocked?"BLOCKED":"LEGACY_READ_ONLY");
 j+=",\"stage\":"+jsonQuote(wifiConfigSelection.stage);
 j+=",\"enabled\":"+String(storedSSID.length()?"true":"false");
 j+=",\"generation\":"+String(wifiConfigSelection.origin==Origin::Atomic?wifiConfigSelection.image.generation:0);
 j+=",\"degraded_copy\":"+String(wifiConfigSelection.degraded?"true":"false");
 j+=",\"last_save_stage\":"+jsonQuote(wifiConfigLastSave.stage)+",\"last_save_error\":"+String(wifiConfigLastSave.error);
 j+=",\"last_save_verified\":"+String(wifiConfigLastSave.verified?"true":"false");
 j+=",\"write_may_have_persisted\":"+String(wifiConfigLastSave.mayHavePersisted?"true":"false");
 j+=",\"write_attempts\":"+String(wifiConfigWriteAttempts)+",\"verified_saves\":"+String(wifiConfigVerifiedSaves);
 j+=",\"unchanged_saves\":"+String(wifiConfigUnchangedSaves)+",\"record_bytes\":112";
 j+=",\"sdk_storage_ram_verified\":"+String(wifiRamStorageVerified?"true":"false");
 return j+",\"legacy_keys_preserved\":true,\"credentials_redacted\":true}";
}
static bool currentCritical(){
 const bool badReset=abnormalReset(esp_reset_reason()),wifi=WiFi.status()==WL_CONNECTED;
 const bool workerUnavailable=bleReady&&(cielo96::ble_worker_snapshot().heartbeat_age_ms>45000UL);
 return (badReset&&!currentBootMarkedHealthy)||(!bleReady&&blePilotAttempted)||(!wifi&&!wifiApOn)||
  workerUnavailable||profileRecovery||otaError||!timeOK()||
  (pvOffObligation&&pvOffFailures>=3)||profileFallbackSuspected||lampControlCritical(0)||lampControlCritical(1);
}
static bool lampControlCritical(uint8_t device){
 // Intentional pause/OTA/lab and initial observation are not failed control.
 const bool inhibited=!currentBootMarkedHealthy||uptimeSeconds()<600||otaBusy||rescueOpen||otaTxn.phase!=OtaPhase::Idle||lab.txArmed;
 const bool expected=device?cieloAlwaysOn:pvControlDesired;
 const bool running=device?cieloChRun:cieloPvRun;
 const bool plannedOff=!device&&pvOffObligation&&!pvDisconnectInterlock&&!pvOffFailures&&pvOffLastGatt&&
  cielo96::ble_link_status(0).connected&&uint32_t(millis()-pvOffLastGatt)<=315000UL;
 const bool recent=bleCommunicationRecent(device)||(!device&&pvWaitingOffCheck())||plannedOff;
 return cielo96::r313::lampFault(expected,running,recent,inhibited);
}
// A start request verifies BOTH current program commands before raising either lamp.
// Verification is asynchronous through the existing single-owner BLE scheduler.
static String diagnosticEvidenceJson();
static String profileWireChecksum(){
 char digest[9];snprintf(digest,sizeof(digest),"%08lx",(unsigned long)cielo96::evidence::wireChecksum(profile));
 return String(digest);
}
static bool workLightPreparing=false;
static uint32_t workLightPreparingAt=0,workLightVerifyPv=0,workLightVerifyCh=0;
static constexpr uint32_t WorkLightVerifyMs=45000UL;
// Temporary lighting uses the serial scheduler and existing safety interlocks.
static const char* workLightBlockReason(bool starting){
 if(rescueOpen)return "Rescate de solo lectura";
 if(otaBusy||otaTxn.phase!=OtaPhase::Idle)return "Termina la actualizacion antes del mantenimiento";
 if(!currentBootMarkedHealthy||!bleReady||!timeOK()||!cielo96::curves::curveValid(profile)||!wifiCoexistReady())
  return "Espera arranque estable, reloj y Bluetooth disponibles";
 if(starting&&(isolated315[0].waiting||isolated315[1].waiting))return "Espera recuperacion independiente de las luces";
 if(!cieloAlwaysOn||!cieloPvRun||!cieloChRun||!pvControlDesired)
  return "Activa primero la programacion de las dos luces";
 if(cieloWatchdogTripped||bleRecoveryBootPvSafe||pvDisconnectInterlock||chSelectiveHold||
    cielo96::ble_worker_snapshot().heartbeat_age_ms>=15000UL)
  return "Bluetooth en recuperacion: mantenimiento no disponible";
 if(customResumePending||cieloChReturnPending||cieloChAwaitResponse||lab.txArmed||lab.scanPending||lab.probePending||
    contrastStage==1||contrastStage==2||contrastStage==4||cadenceTrial15||pezManual||chiManual)
  return "Termina la prueba o el retorno pendiente antes del mantenimiento";
 if(pvOffObligation&&pvSafety!=PvSafetyState::OffGattOk&&(starting||desiredPv().brightness>0))
  return "Apagado de seguridad pendiente: espera su confirmacion";
 return nullptr;
}
static void workLightRefreshSchedule(){
 queue.cancel_pending(cielo::ble::Device::PezVerde);
 queue.cancel_pending(cielo::ble::Device::Chihiros);
 lastPvDesired=false;lastChDesired=false;lastScheduleAt=millis()-30000UL;
}
static void workLightCancel(const char* reason){
 if(!workLight.active()&&!workLightPreparing)return;
 workLightPreparing=false;workLight.cancel();workLightEndReason=reason;workLightRefreshSchedule();
 record("MANTENIMIENTO_CANCELADO",reason);
}
static void workLightBegin(){
 auto current=programLevels();
 if(lastPvDesired&&lastPvDesiredAt)current.pv=prevPv;
 if(pvOffObligation)current.pv={0,0,0,0};
 if(lastChDesired&&lastChDesiredAt)current.ch=prevCh;
 workLightPreparing=false;
 workLight.start(millis(),current);workLightEndReason="Sesion en curso";workLightRefreshSchedule();
 record("MANTENIMIENTO_INICIO","Comunicacion de ambas luces confirmada; subida 10 min");
}
static void workLightTick(){
 if(!workLight.active()&&!workLightPreparing)return;
 if(const char* reason=workLightBlockReason(false)){workLightCancel(reason);return;}
 if(workLightPreparing){
  if(uint32_t(millis()-workLightPreparingAt)>=WorkLightVerifyMs){
   workLightCancel("No se ha confirmado la comunicacion de ambas luces");return;
  }
  // A connected flag or an old GATT result cannot unlock the ramp.
  if(cieloPvConfirmed!=workLightVerifyPv && cieloChConfirmed!=workLightVerifyCh &&
     bleCommunicationRecent(0)&&bleCommunicationRecent(1)&&!queue.busy()){
   if(const char* reason=workLightBlockReason(true)){workLightCancel(reason);return;}
   workLightBegin();
  }
  return;
 }
 if(workLight.advance(millis())){
  workLightRefreshSchedule();
  if(workLight.active())record("MANTENIMIENTO_LISTO","Consigna de trabajo 50/50/50 y fondo azul 15%; optica no medida");
  else {workLightEndReason="Retorno a la programacion completado";record("MANTENIMIENTO_FIN",workLightEndReason);}
 }
}
static String workLightJson(){
 const uint32_t now=millis();const auto levels=workLight.output(now,programLevels());
 const char* reason=workLightBlockReason(true);
 String j="{\"active\":"+String(workLight.active()?"true":"false")+",\"phase\":"+jsonQuote(workLightPreparing?"checking":workLight.phaseName());
 j+=",\"can_start\":"+String(!workLight.active()&&!workLightPreparing&&!reason?"true":"false")+",\"unavailable_reason\":"+jsonQuote(reason?reason:"");
 j+=",\"preparing\":"+String(workLightPreparing?"true":"false");
 j+=",\"verification_timeout_sec\":45";
 j+=",\"elapsed_sec\":"+String(workLight.elapsed(now)/1000UL)+",\"remaining_sec\":"+String((workLight.remaining(now)+999UL)/1000UL);
 j+=",\"rise_sec\":600,\"return_sec\":120,\"interval_ms\":10000,\"ticks\":"+String(workLightTicks);
 j+=",\"target_ch\":[50,50,50],\"target_pv\":[96,150,210,15]";
 j+=",\"requested_ch\":["+String(levels.ch.r)+","+String(levels.ch.g)+","+String(levels.ch.b)+"]";
 j+=",\"requested_pv\":["+String(levels.pv.r)+","+String(levels.pv.g)+","+String(levels.pv.b)+","+String(levels.pv.brightness)+"]";
 j+=",\"last_end_reason\":"+jsonQuote(workLightEndReason)+",\"saved_profile_unchanged\":true,\"resume_after_reboot\":false,\"optically_verified\":false}";
 return j;
}
static void workLightStart(){
 if(srv.arg("confirm")!="INICIAR_MANTENIMIENTO")return fail(400,"Inicia mantenimiento desde su boton");
 if(workLight.active()){
  if(workLight.phase()==cielo96::worklight::Phase::Returning)return fail(409,"Espera a que termine el retorno de mantenimiento");
  return jsonSend(200,workLightJson()); // duplicate request never restarts ramp
 }
 if(workLightPreparing)return jsonSend(200,workLightJson()); // duplicate clicks do not extend the deadline
 if(const char* reason=workLightBlockReason(true))return fail(423,reason);
 workLightPreparing=true;workLightPreparingAt=millis();
 workLightVerifyPv=cieloPvConfirmed;workLightVerifyCh=cieloChConfirmed;
 workLightEndReason="Comprobando luces";
 workLightRefreshSchedule();
 // Re-send only the CURRENT program. At night this is an OFF, never a test flash.
 if(pvOffObligation)pvOffNextTry=millis();
 record("MANTENIMIENTO_COMPROBANDO","Confirmar ambas consignas actuales antes de subir la luz");
 jsonSend(200,workLightJson());
}
static void workLightStop(){
 if(workLightPreparing){workLightCancel("Inicio cancelado");return jsonSend(200,workLightJson());}
 if(workLight.stop(millis(),programLevels())){
  workLightRefreshSchedule();record("MANTENIMIENTO_RETORNO","Transicion 2 min hacia la programacion actual");
 }
 jsonSend(200,workLightJson());
}
static void statusJson(){
 auto p=desiredPv();auto c=desiredCh();bool w=WiFi.status()==WL_CONNECTED;
 String j;j.reserve(4500);
 j="{\"firmware\":\""+String(VERSION)+"\",\"ble\":"+String(bleReady?"true":"false")+",\"clockValid\":"+String(clockEvidenceTrusted()?"true":"false");
 j+=",\"clock\":"+jsonQuote(clockEvidenceTrusted()?dateTime():String("Hora pendiente de sincronizacion"))+",\"wifi\":"+(w?String("true"):String("false"));
 j+=",\"ip\":\"192.168.4.1\",\"homeIp\":"+jsonQuote(w?WiFi.localIP().toString():String(""));
 j+=",\"homeSsid\":"+jsonQuote(w?WiFi.SSID():storedSSID);
 j+=",\"wifiRssi\":"+String(w?WiFi.RSSI():0);
 j+=",\"deviceClockEpoch\":"+(clockEvidenceTrusted()?String(uint32_t(time(nullptr))):String("null"));
 j+=",\"wifiStatus\":"+jsonQuote(w?"Router conectado":"No conectado")+",\"wifiConnecting\":false,\"wifiStage\":"+jsonQuote(w?"CONECTADA":"SIN_RED");
 j+=",\"manual\":"+String(pezManual?"true":"false")+",\"power\":"+String(p.brightness>0?"true":"false");
 j+=",\"rgb\":["+String(p.r)+","+String(p.g)+","+String(p.b)+"],\"brightness\":"+String(p.brightness);
 j+=",\"points\":"+jsonQuote(pointsPv())+",\"chiPoints\":"+jsonQuote(pointsCh());
 j+=",\"profileGeneration\":"+String(profile.generation)+",\"profileSchemaVersion\":2";
 j+=",\"cadence\":"+cadenceJson();
 j+=",\"diagnostic_evidence\":"+diagnosticEvidenceJson();
 j+=",\"cieloV4\":"+cieloModeJson();
 j+=",\"work_light\":"+workLightJson();
 j+=",\"wifi_config\":"+wifiConfigJson();
 j+=",\"boot_id\":"+String(previousBootCount+1);
 j+=",\"health\":{\"boot_ready\":"+String(currentBootMarkedHealthy?"true":"false");
 j+=",\"current_critical\":"+String(currentCritical()?"true":"false");
 j+=",\"pv_control_critical\":"+String(lampControlCritical(0)?"true":"false")+",\"ch_control_critical\":"+String(lampControlCritical(1)?"true":"false");
 j+=",\"profile_fallback_suspected\":"+String(profileFallbackSuspected?"true":"false");
 j+=",\"worker_unresponsive\":"+String(bleReady&&cielo96::ble_worker_snapshot().heartbeat_age_ms>45000UL?"true":"false")+"}";
 j+=",\"chActive\":"+String(cieloChRun?"true":"false")+",\"chEvening\":"+String(cieloChRun?"true":"false")+",\"chContinuous\":"+String(cieloChRun?"true":"false");
 j+=",\"chStatus\":"+jsonQuote(cieloChRun?"Natural V4: control por CIELO":cieloChReturnPending||cieloChAwaitResponse?"Restaurando curva de My Chihiros":"My Chihiros: curva personalizada");
 j+=",\"chEveningStatus\":"+jsonQuote(cieloChRun?"NATURAL_V4_ACTIVA":"MY_CHIHIROS")+",\"bleFailures\":"+String(bleResultErrors);
 j+=",\"txFrames\":"+String(devices[0].write_calls)+",\"txBatches\":"+String(devices[0].completed);
 j+=",\"bleError\":"+jsonQuote(lastBleError)+",\"bleLive\":false,\"storm\":false,\"stormStatus\":\"No disponible en R4 DEV\"";
 j+=",\"chFrames\":"+String(devices[1].write_calls)+",\"chFailures\":"+String(devices[1].errors);
 j+=",\"chLiveRgb\":["+String(c.r)+","+String(c.g)+","+String(c.b)+"],\"chLiveFailures\":0,\"chAutoAttempts\":"+String(chiAutoAttempted?1:0);
 j+=",\"otaPaired\":"+String("false")+"}";
 jsonSend(200,j);
}
#include "cielo_diagnostic_json.inc"
static bool otaNetworkReady();
static String labJson(){
 const bool connected=WiFi.status()==WL_CONNECTED;
 const bool clockOK=time(nullptr)>1700000000L;
 const bool profOK=cielo96::profileValid(profile);
 const uint32_t age=millis();
 String j;j.reserve(2600);
 j="{\"schema\":\"cielo-lab-v1\",\"running\":"+String(lab.running?"true":"false");
 j+=",\"session_elapsed_sec\":"+String(lab.running?(age-lab.started)/1000UL:0);
 j+=",\"samples\":"+String(lab.samples)+",\"sample_interval_ms\":15000";
 j+=",\"checks\":{\"wifi\":"+String(connected?"true":"false");
 j+=",\"coexistence\":"+String(wifiCoexistReady()?"true":"false");
 j+=",\"clock\":"+String(clockOK?"true":"false");
 j+=",\"profile_crc\":"+String(profOK?"true":"false");
 j+=",\"ap\":"+String(wifiApOn?"true":"false");
 j+=",\"ble_worker\":"+String(bleReady?"true":"false")+"}";
 j+=",\"rssi_min\":"+String(lab.samples?lab.rssiMin:0)+",\"rssi_max\":"+String(lab.samples?lab.rssiMax:0);
 j+=",\"heap_min\":"+String(lab.samples?lab.heapMin:0);
 j+=",\"heap_largest_block_min\":"+String(lab.samples?lab.heapLargestMin:0);
 j+=",\"loop_max_gap_ms\":"+String(lab.loopMaxGapMs);
 j+=",\"wifi_drop_delta\":"+String(wifiDisconnects-lab.baselineWifiDrops);
 j+=",\"ble_error_delta\":"+String(bleResultErrors-lab.baselineBleErrors);
 j+=",\"http_requests_delta\":"+String(httpCount-lab.baselineHttp);
 j+=",\"browser_rtt\":{\"samples\":"+String(lab.browserSamples);
 j+=",\"avg_ms\":"+String(lab.browserAvgMs)+",\"max_ms\":"+String(lab.browserMaxMs)+"}";
 j+=",\"discovery_scan\":{\"requested\":"+String(lab.scanRequests);
 j+=",\"completed\":"+String(lab.scanCompleted)+",\"rejected\":"+String(lab.scanRejects)+",\"timeouts\":"+String(lab.scanTimeouts);
 j+=",\"pending\":"+String(lab.scanPending?"true":"false");
 j+=",\"last_scan_duration_ms\":"+String(lab.lastScan.elapsed_ms);
 j+=",\"found_pez_verde\":"+String(lab.lastScan.pez_found?"true":"false");
 j+=",\"pez_rssi\":"+String(lab.lastScan.pez_rssi);
 j+=",\"found_chihiros\":"+String(lab.lastScan.chihiros_found?"true":"false");
 j+=",\"chihiros_rssi\":"+String(lab.lastScan.chihiros_rssi);
 j+=",\"advertisements\":"+String(lab.lastScan.advertised);
 j+=",\"named_advertisements\":"+String(lab.lastScan.named);
 j+=",\"anonymous_advertisements\":"+String(lab.lastScan.unnamed);
 j+=",\"active_scan\":true,\"scan_duration_requested_sec\":5";
 j+=",\"nearby\":[";
 for(uint8_t i=0;i<lab.lastScan.observed_count;i++){
  const auto& entry=lab.lastScan.observed[i];
  if(i)j+=",";
  j+="{\"name\":"+jsonQuote(String(entry.name));
  j+=",\"rssi\":"+String(entry.rssi);
  j+=",\"nordic_uart\":"+String(entry.nus?"true":"false")+"}";
 }
 j+="]}";
 j+=",\"gatt_probe\":{\"requested\":"+String(lab.probeRequests);
 j+=",\"completed\":"+String(lab.probeCompleted)+",\"rejected\":"+String(lab.probeRejected);
 j+=",\"timeouts\":"+String(lab.probeTimeouts)+",\"pending\":"+String(lab.probePending?"true":"false");
 j+=",\"devices\":[";
 for(uint8_t k=0;k<2;k++){
  if(k)j+=",";
  const auto& probe=lab.probeResults[k];
  j+="{\"device\":"+jsonQuote(k?"chihiros":"pez_verde");
  j+=",\"success\":"+String(probe.success?"true":"false");
  j+=",\"service\":"+String(probe.service?"true":"false");
  j+=",\"characteristic\":"+String(probe.characteristic?"true":"false");
  j+=",\"duration_ms\":"+String(probe.elapsed_ms);
  j+=",\"reason\":"+jsonQuote(String(probe.reason))+"}";
 }
 j+="]}";
 j+=",\"links\":{\"pez_verde\":{";
 for(uint8_t linkIndex=0;linkIndex<2;linkIndex++){
  const auto link=cielo96::ble_link_status(linkIndex);
  if(linkIndex)j+=",\"chihiros\":{";
  j+="\"connected\":"+String(link.connected?"true":"false");
  j+=",\"idle_released\":"+String(link.idle_released?"true":"false");
  j+=",\"connection_pending\":"+String(link.connection_pending?"true":"false");
  j+=",\"pending_age_ms\":"+String(link.pending_age_ms);
  j+=",\"released_to_app\":"+String(link.released_to_app?"true":"false");
  j+=",\"release_count\":"+String(link.release_count);
  j+=",\"last_disconnect_ms\":"+String(link.last_disconnect_ms)+"}";
 }
 j+="}";
 j+=",\"chihiros_contrast\":{\"stage\":"+jsonQuote(contrastStageName());
 j+=",\"expected_before\":[70,65,60],\"test_rgb\":[30,30,30]";
 j+=",\"elapsed_sec\":"+String(contrastStartedAt?(age-contrastStartedAt)/1000UL:0);
 j+=",\"manual_gatt_completed\":"+String(contrastStage>=2&&contrastStage!=3?"true":"false");
 j+=",\"contrast_observed_by_user\":"+String(contrastObserved?"true":"false");
 j+=",\"optical_restoration_confirmed\":false}";
 j+=",\"chihiros_my_curve\":{\"experimental\":true,\"confirmed_optically\":false";
 j+=",\"pending\":"+String(customResumePending?"true":"false");
 j+=",\"requests\":"+String(customResumeOk+customResumeFailed+(customResumePending?1:0));
 j+=",\"gatt_ok\":"+String(customResumeOk)+",\"gatt_failed\":"+String(customResumeFailed);
 j+=",\"last_result\":"+jsonQuote(customResumeLast)+"}";
 j+=",\"lighting\":{\"scheduler_enabled\":"+String(cieloPvRun||cieloChRun?"true":"false")+",\"gatt_tx_armed\":"+String(labTxEnabled()?"true":"false");
 j+=",\"tx_window_remaining_sec\":"+String(labTxEnabled()?(lab.txUntil-age)/1000UL:0);
 j+=",\"tx_arm_count\":"+String(lab.txArmCount)+",\"tx_blocked\":"+String(lab.txBlocked);
 j+=",\"dry_run_checks\":"+String(lab.dryRunChecks);
 j+=",\"dry_run_checksum\":"+String(lab.dryRunChecksum);
 j+=",\"dry_run_pez_rgb\":["+String(lab.pvSimR)+","+String(lab.pvSimG)+","+String(lab.pvSimB)+"]";
 j+=",\"dry_run_pez_brightness\":"+String(lab.pvSimBrightness);
 j+=",\"dry_run_chihiros_rgb\":["+String(lab.chSimR)+","+String(lab.chSimG)+","+String(lab.chSimB)+"]";
 j+=",\"pv_tx_frames\":"+String(devices[0].write_calls);
 j+=",\"ch_tx_frames\":"+String(devices[1].write_calls);
 j+=",\"chihiros_auto_verified\":false,\"auto_command_disabled\":true}}";
 return j;
}
static void labTick(){
 const uint32_t now=millis();
 cielo96::BleCustomResumeResult custom{};
 while(cielo96::ble_custom_resume_result(custom)){
  if(!cielo96::r314::matching_return(customExpectedRequestId,custom.request_id,customResumePending)){
   customStaleResponses++;
   record("CH_03_RESPUESTA_ANTIGUA",String("Ignorada respuesta de solicitud ")+String(custom.request_id)+"; actual="+String(customExpectedRequestId));
   continue;
  }
  customExpectedRequestId=0;
  customResumePending=false;customResumeLastMs=now;
  customResumeLast=String(custom.reason)+" "+String(custom.duration_ms)+" ms; verificacion visual pendiente";
  if(custom.success){
   customResumeOk++;if(contrastStage==4)contrastStage=5;
   record("CH_CURVA_MYCH_GATT_OK",customResumeLast);
  }else{
   customResumeFailed++;if(contrastStage==4)contrastStage=6;
   record("CH_CURVA_MYCH_FALLO",customResumeLast);
  }
  if(cieloChAwaitResponse){
   cieloChAwaitResponse=false;
   if(custom.success){
    cieloReturnOk++;cieloChWasDriven=false;lastChDesired=false;
    cieloReturnTries=0;cieloChReturnPending=false;
    if(!prefs.putBool("v4_ch_takeover",false))
     record("V4_NVS_AVISO","No se pudo limpiar marca de control anterior");
    cieloReturnReason="Curva personalizada My Chihiros: GATT OK (efecto optico no medido)";
    record("V4_RETORNO_GATT_OK",cieloReturnReason);
   }else{
    cieloReturnFailed++;
    if(cieloReturnTries<2){
     cieloChReturnPending=true;cieloReturnRetryAt=now+8000UL;
     record("V4_RETORNO_REINTENTO","Fallo 0x03; reintento unico despues de 8 segundos");
    }else{
     cieloChReturnPending=false;
     cieloReturnReason="Retorno My Chihiros fallo 2 veces; usar My Chihiros";
     record("V4_RETORNO_FALLO",cieloReturnReason);
    }
   }
  }
 }
 if(customResumePending && now-customResumeRequested>24000UL){
  customExpectedRequestId=0;
  customResumePending=false;customResumeFailed++;
  customResumeLast="Sin respuesta de la tarea BLE en 24 s; no repetir automaticamente";
  if(contrastStage==4)contrastStage=6;
  if(cieloChAwaitResponse){
   cieloChAwaitResponse=false;cieloReturnFailed++;
   if(cieloReturnTries<2){
    cieloChReturnPending=true;cieloReturnRetryAt=now+8000UL;
   }else{
    cieloChReturnPending=false;cieloReturnReason="Retorno 0x03 agotado, utiliza My Chihiros";
   }
  }
  record("CH_CURVA_MYCH_TIMEOUT",customResumeLast);
 }
 if(contrastStage==1 && now-contrastStartedAt>30000UL){
  contrastStage=3;
  lab.txArmed=false;
  record("CH_CONTRASTE_TIMEOUT","30/30/30 no confirmado por tarea BLE; control manual desde My Chihiros");
 }
 if(contrastStage==2 && now-contrastManualAt>75000UL){
  contrastStage=7;lab.txArmed=false;
  cielo96::ble_release_request(1);
  record("CH_CONTRASTE_CADUCADO","No se solicito retorno a curva en 75s; recuperar desde My Chihiros");
 }
 if(lab.loopLast && now-lab.loopLast>lab.loopMaxGapMs)lab.loopMaxGapMs=now-lab.loopLast;
 lab.loopLast=now;
 cielo96::BleProbeResult probe{};
 while(cielo96::ble_probe_result(probe)){
  lab.probeResults[probe.device==1?1:0]=probe;
  lab.probeCompleted++;lab.probePending=false;
  record(probe.success?"LAB_GATT_PROBE_OK":"LAB_GATT_PROBE_FALLO",
   String(probe.device?"CH ":"PV ")+String(probe.reason)+" "+String(probe.elapsed_ms)+"ms sin escrituras");
 }
 if(lab.probePending && now-lab.probeStartedMs>20000UL){
  lab.probePending=false;lab.probeTimeouts++;
  record("LAB_GATT_PROBE_TIMEOUT","Enlace no contestó en 20s; no iniciar otra sonda");
 }
 cielo96::BleScanResult result{};
 while(cielo96::ble_scan_result(result)){
  lab.lastScan=result;lab.scanCompleted++;lab.scanPending=false;
  record("LAB_SCAN_RESULT",String("PV=")+(result.pez_found?"1":"0")+" CH="+(result.chihiros_found?"1":"0")+" anuncios="+String(result.advertised)+" con_nombre="+String(result.named)+" anonimos="+String(result.unnamed));
 }
 if(lab.scanPending && now-lab.scanStartedMs>16000UL){
  lab.scanPending=false;lab.scanTimeouts++;
  record("LAB_SCAN_TIMEOUT","Escaneo sin respuesta tras 16 segundos");
 }
 if(lab.txArmed && (int32_t)(now-lab.txUntil)>=0){
  lab.txArmed=false;
  record("LAB_TX_CADUCADA","Envios bloqueados; restauracion optica NO garantizada");
 }
 if(pezManual && (int32_t)(now-pezManualUntil)>=0)pezManual=false;
 if(chiManual && (int32_t)(now-chiManualUntil)>=0)chiManual=false;
 if(!lab.running || now-lab.lastSample<15000UL)return;
 lab.lastSample=now;lab.samples++;
 if(WiFi.status()==WL_CONNECTED){
  int16_t rssi=WiFi.RSSI();
  if(rssi<lab.rssiMin)lab.rssiMin=rssi;
  if(rssi>lab.rssiMax)lab.rssiMax=rssi;
 }
 const uint32_t heap=heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
 const uint32_t block=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
 if(heap<lab.heapMin)lab.heapMin=heap;
 if(block<lab.heapLargestMin)lab.heapLargestMin=block;
 if(timeOK()){
  const auto pv=cielo::at(profile.pv,profile.pvCount,minuteOfDay());
  const auto ch=cielo::at(profile.ch,profile.chCount,minuteOfDay());
  lab.pvSimR=pv.r;lab.pvSimG=pv.g;lab.pvSimB=pv.b;lab.pvSimBrightness=pv.brightness;
  lab.chSimR=ch.r;lab.chSimG=ch.g;lab.chSimB=ch.b;
  lab.dryRunChecksum^=(uint32_t(pv.r)<<24)^(uint32_t(pv.brightness)<<16)^(uint32_t(ch.r)<<8)^uint32_t(ch.b);
  lab.dryRunChecks++;
 }
}
static void labStart(){
 lab=LabState{};
 lab.running=true;lab.started=millis();lab.lastSample=millis()-15000UL;
 lab.baselineWifiDrops=wifiDisconnects;lab.baselineBleErrors=bleResultErrors;lab.baselineHttp=httpCount;
 record("LAB_INICIO","Muestreo simultaneo WiFi RAM reloj curvas HTTP; sin GATT");
}
static String restartHistoryJson(){
 String j="[";
 for(uint8_t i=0;i<restartJournal.count;i++){
  if(i)j+=",";const auto&e=cielo96::restarts::at(restartJournal,i);
  j+="{\"boot_id\":"+String(e.boot)+",\"previous_boot_id\":"+String(e.previous);
  j+=",\"boot_epoch\":"+String(e.epoch)+",\"reset_reason\":"+jsonQuote(resetReasonName((esp_reset_reason_t)e.reset));
  j+=",\"ble_recovery\":"+String(e.bleRecovery?"true":"false");
  j+=",\"stall_epoch\":"+String(e.stallEpoch)+",\"stall_ms\":"+String(e.stallMs);
  j+=",\"phase\":"+jsonQuote(cielo96::ble_worker_phase_name(e.phase));
  j+=",\"device\":"+String(e.device)+",\"outcome\":"+jsonQuote(e.outcome?"COMMUNICATION_RECOVERED":"PENDING");
  j+=",\"recovered_epoch\":"+String(e.recoveredEpoch);
  // Anotar inconsistencias historicas sin reescribir ni inventar fechas NVS.
  const time_t nowEpoch=time(nullptr);
  const bool trustedNow=clockEvidenceTrusted()&&nowEpoch>0;
  const bool futureEpoch=trustedNow&&e.epoch>(uint32_t(nowEpoch)+86400UL);
  j+=",\"boot_epoch_quality\":"+jsonQuote(e.epoch==0?"MISSING":futureEpoch?"FUTURE_UNTRUSTED":"UNVERIFIED_HISTORICAL");
  bool nextBootRecovered=false;
  if(!e.outcome && i+1<restartJournal.count){
   const auto& next=cielo96::restarts::at(restartJournal,i+1);
   nextBootRecovered=(next.previous==e.boot && next.outcome==1);
  }
  j+=",\"following_boot_recovered\":"+String(nextBootRecovered?"true":"false")+"}";
 }
 return j+"]";
}
// Passive profile and delivery diagnostics; never submit commands or modify curves.
static cielo96::health314::Levels profileLevels314(uint8_t d,int minute){
 if(d){const auto v=cielo::at(profile.ch,profile.chCount,minute);return {v.r,v.g,v.b,0};}
 const auto v=cielo::at(profile.pv,profile.pvCount,minute);return {v.r,v.g,v.b,v.brightness};
}
static cielo96::health314::Levels profileCurrent317(uint8_t d){
 if(d){const auto v=programCh();return {v.r,v.g,v.b,0};}
 const auto v=programPv();return {v.r,v.g,v.b,v.brightness};
}
static uint32_t profileLitSamples314[2]{},profileOffSamples314[2]{},profileUnknownSamples314=0;
static void profileStateSample314(){
 if(!clockEvidenceTrusted()||!cielo96::profileValid(profile)){++profileUnknownSamples314;return;}
 const int minute=minuteOfDay();bool any=false;
 for(uint8_t d=0;d<2;d++){
  bool lit=cielo96::health314::lit(profileLevels314(d,minute),d==0);
  if(lit)++profileLitSamples314[d];else ++profileOffSamples314[d];any|=lit;
 }
 if(any)++cieloDaySamples;else ++cieloNightSamples;
}
static uint32_t healthLastBusy314=0,healthLastDue314=0;
static uint64_t healthLastSample314=0;
static void healthSample314(uint32_t heap,uint32_t largest){
 if(uptimeSeconds()<600 || otaBusy||otaTxn.phase!=OtaPhase::Idle||rescueOpen||workLight.active()||lab.txArmed)return;
 nvs_stats_t nvs{};bool nvsOk=nvs_get_stats("nvs",&nvs)==ESP_OK;
 const uint32_t due=cadenceDiagnostics.due-healthLastDue314,busy=cadenceDiagnostics.busy-healthLastBusy314;
 healthLastDue314=cadenceDiagnostics.due;healthLastBusy314=cadenceDiagnostics.busy;
 cielo96::health314::Sample v{};
 v.heap=heap;v.fragmentation=uint32_t(cielo96::diag::fragmentationPct(heap,largest));
 for(uint8_t i=0;i<3;++i)stableLatency315[i].sample(i==2?1000:250);
 v.pv95=stableLatency315[1].window.p95();v.ch95=stableLatency315[2].window.p95();
 // Independent classes own latency warnings; legacy trend tracks other metrics only.
 v.latencyValid=false;
 v.queueValid=due>=10;v.busyBp=cielo96::evidence::basisPoints(busy,due);
 v.stack=uxTaskGetStackHighWaterMark(nullptr);
 v.nvsValid=nvsOk;v.nvsFree=nvs.free_entries;v.nvsReserve=activeDiagnosticReserve();
 const uint32_t previous=healthTrend314.flags;healthTrend314.sample(v);healthLastSample314=uptimeMillis64();
 if(previous!=healthTrend314.flags)record("SALUD_TENDENCIA",String("Mascara anterior ")+String(previous)+" actual "+String(healthTrend314.flags));
}
static bool profileControl314(uint8_t d){
 return clockEvidenceTrusted()&&cielo96::profileValid(profile)&&bleReady&&!cieloWatchdogTripped&&
 !rescueOpen&&!otaBusy&&otaTxn.phase==OtaPhase::Idle&&!workLight.active()&&!workLightPreparing&&!lab.txArmed&&!cadenceTrial15&&
 (d?(cieloChRun&&!chiManual&&!chSelectiveHold&&!cieloChReturnPending&&!cieloChAwaitResponse&&!customResumePending):
    (cieloPvRun&&pvControlDesired&&!pezManual&&!bleRecoveryBootPvSafe&&!pvDisconnectInterlock));
}
static uint64_t mismatchSince314[2]{},maxMismatch314[2]{},lastMismatchDuration314[2]{};
static uint64_t lastProfileCheck314=0;
static void profileDeliveryTick314(){
 const uint64_t now=uptimeMillis64();
 if(now-lastProfileCheck314<5000ULL)return;lastProfileCheck314=now;
 for(uint8_t d=0;d<2;d++){
  auto& v=delivery314[d];
  if(!profileControl314(d)){v.invalidate();mismatchSince314[d]=0;continue;}
  if(!v.hasAck||!v.ackApplicable){mismatchSince314[d]=0;continue;}
  const auto expected=profileCurrent317(d);
  if(cielo96::health314::equivalent(expected,v.ack,d==0)){
   if(mismatchSince314[d]){lastMismatchDuration314[d]=now-mismatchSince314[d];
    if(lastMismatchDuration314[d]>maxMismatch314[d])maxMismatch314[d]=lastMismatchDuration314[d];}
   mismatchSince314[d]=0;
  }else if(!mismatchSince314[d])mismatchSince314[d]=now;
 }
}
static String levelsJson314(cielo96::health314::Levels v,uint8_t d){
 String j="["+String(v.r)+","+String(v.g)+","+String(v.b);
 if(!d)j+=","+String(v.brightness);return j+"]";
}
template<class Output> static void appendHealth314(Output& j,bool critical,bool historical){
 using namespace cielo96::health314;
 const uint64_t now=uptimeMillis64();
 nvs_stats_t stats{};const bool valid=nvs_get_stats("nvs",&stats)==ESP_OK;
 const size_t reserve=activeDiagnosticReserve();const char* pressure=pressureName(valid,stats.free_entries,reserve);
 const bool warning=strcmp(pressure,"NORMAL")||healthTrend314.flags||
  stableLatency315[0].warning||stableLatency315[1].warning||stableLatency315[2].warning||
  isolated315[0].waiting||isolated315[1].waiting||
  bleClass314[0].recentWarning(now)||bleClass314[1].recentWarning(now)||
  (WiFi.status()!=WL_CONNECTED&&wifiApOn);
 const bool observing=!currentBootMarkedHealthy||!bleReady||uptimeSeconds()<600;
 const bool clockTrusted=clockEvidenceTrusted();
 const bool criticalNow=critical||(!observing&&!clockTrusted);
 j+=",\"smooth317\":{\"held_checks\":"+String(smooth317.held)+",\"pv_changes\":"+String(smooth317.changes[0])+",\"ch_changes\":"+String(smooth317.changes[1])+",\"min_gap_ms\":"+String(smooth317.minGap)+",\"gap_scope\":\"ALL_MATCHED_CHANGES_INCLUDING_SAFETY\",\"max_gap_ms\":"+String(smooth317.maxGap)+",\"accelerated\":"+String(smoothGate317.accelerated&&!smoothManual30?"true":"false")+",\"manual_30s\":"+String(smoothManual30?"true":"false")+",\"fallbacks\":"+String(smoothGate317.fallbacks)+"}";
 j+=",\"health_v2\":{\"state\":"+jsonQuote(summary(criticalNow,observing,warning));
 j+=",\"critical_now\":"+String(criticalNow?"true":"false")+",\"warning_now\":"+String(warning?"true":"false");
 j+=",\"historical_events_present\":"+String(historical?"true":"false");
 j+=",\"clock_trusted\":"+String(clockTrusted?"true":"false");
 j+=",\"home_wifi_connected\":"+String(WiFi.status()==WL_CONNECTED?"true":"false");
 j+=",\"profile_valid\":"+String(cielo96::profileValid(profile)?"true":"false");
 j+=",\"pv_control_critical\":"+String(lampControlCritical(0)?"true":"false")+",\"ch_control_critical\":"+String(lampControlCritical(1)?"true":"false");
 j+=",\"optical_verification\":false,\"automatic_restart_from_trend\":false,\"nvs\":{\"pressure\":"+jsonQuote(pressure);
 j+=",\"free_entries\":"+(valid?String(stats.free_entries):String("null"))+",\"reserve_entries\":"+String(reserve);
 j+=",\"margin_entries\":"+(valid?String(int32_t(stats.free_entries)-int32_t(reserve)):String("null"));
 j+=",\"optional_guard_extra_entries\":16,\"low_space_retry_ms\":1800000,\"diagnostic_deferred\":"+String(diagPressureDeferred?"true":"false");
 j+=",\"redundant_blob_writes_avoided\":"+String(diagBlobAvoided)+"}";
 j+=",\"smooth_history317_fields\":[\"epoch\",\"uptime_ms32\",\"device_0_pv_1_ch\",\"gatt_duration_ms\",\"previous_known\",\"old_r\",\"old_g\",\"old_b\",\"old_brightness\",\"new_r\",\"new_g\",\"new_b\",\"new_brightness\"],\"smooth_history317\":[";
 for(uint8_t i=0;i<smooth317.count;i++){
  const auto& e=smooth317.history[(smooth317.head+24-smooth317.count+i)%24];
  if(i)j+=",";
  j+="["+String(e.epoch)+","+String(e.uptime)+","+String(e.device)+","+String(e.latency)+","+String(e.prior?1:0);
  for(uint8_t k=0;k<4;k++)j+=","+String(e.old[k]);
  for(uint8_t k=0;k<4;k++)j+=","+String(e.next[k]);
  j+="]";
 }
 j+="]";
 j+=",\"trend\":{\"samples\":"+String(healthTrend314.samples)+",\"interval_ms\":900000,\"consecutive_required\":3";
 j+=",\"last_sample_age_ms\":"+(healthTrend314.samples?uptimeText(now-healthLastSample314):String("null"));
 j+=",\"flags_mask\":"+String(healthTrend314.flags)+",\"flags\":[";
 const char* names[]={"HEAP","FRAGMENTATION","PV_LATENCY","CH_LATENCY","BUSY_CHECKPOINTS","STACK","NVS"};
 bool comma=false;for(uint8_t i=0;i<7;i++)if(healthTrend314.flags&(1UL<<i)){if(comma)j+=",";j+=jsonQuote(names[i]);comma=true;}
 j+="],\"baseline_heap\":"+(healthTrend314.samples?String(healthTrend314.baseline.heap):String("null"));
 j+=",\"baseline_pv_p95\":"+(healthTrend314.baseline.latencyValid?String(healthTrend314.baseline.pv95):String("null"));
 j+=",\"baseline_ch_p95\":"+(healthTrend314.baseline.latencyValid?String(healthTrend314.baseline.ch95):String("null"))+"}";
 j+=",\"recovery315\":{\"night_plan\":"+jsonQuote(cielo96::r315::nightPlanName(bootNightPlan315));
 j+=",\"night_plan_scope\":\"CURRENT_ELIGIBILITY_AFTER_POWER_BOOT_NOT_EXECUTION\"";
 j+=",\"night_probe_enabled\":false,\"restart_dirty\":"+String(restartJournalDirty?"true":"false");
 j+=",\"restart_exact_esp_error_available\":false";
 j+=",\"restart_write_status\":"+jsonQuote(restartWriteStatus315);
 j+=",\"restart_retry_ms\":"+String(cielo96::r315::restartRetryMs(restartJournalWriteFailed315));
 j+=",\"restart_space_deferrals\":"+String(restartWritesSkippedForSpace)+",\"latency_classes\":[";
 const char* classNames[]={"PV_OFF","PV_RGB","CH_APPLY"};
 for(uint8_t i=0;i<3;++i){if(i)j+=",";const auto& c=stableLatency315[i];
  j+="{\"class\":"+jsonQuote(classNames[i])+",\"samples\":"+String(c.window.count);
  j+=",\"p95_ms\":"+(c.window.p95()?String(c.window.p95()):String("null"));
  j+=",\"baseline_ms\":"+(c.baseline?String(c.baseline):String("null"));
  j+=",\"warning\":"+String(c.warning?"true":"false")+"}";
 }j+="]}";
 j+=",\"isolated_recovery315\":{\"scope\":\"CURRENT_BOOT_MATCHED_GATT_NOT_OPTICAL\",\"ch_isolated_recovery_decisions\":"+String(isolatedReturnAvoided315)+",\"devices\":[";
 for(uint8_t d=0;d<2;++d){if(d)j+=",";const auto& v=isolated315[d];
  j+="{\"device\":"+jsonQuote(d?"chihiros":"pez_verde")+",\"state\":"+jsonQuote(v.state());
  j+=",\"backoff_remaining_ms\":"+String(v.remaining(millis()))+",\"episodes\":"+String(v.episodes);
  j+=",\"attempts\":"+String(v.attempts)+",\"recovered_gatt\":"+String(v.recovered)+",\"failed_results\":"+String(v.failures);
  j+=",\"link_losses\":"+String(v.losses)+",\"stale_results\":"+String(v.stale)+",\"dispatch_rejected\":"+String(v.rejects)+"}";
 }j+="]}";
 j+=",\"off_event_summary\":{\"scope\":\"CURRENT_BOOT\",\"events\":[";
 const char* labels[]={"PV_POWER_OFF_ENCOLADO","PV_POWER_OFF_INTENTO","PV_POWER_OFF_GATT_OK"};
 for(uint8_t i=0;i<3;i++){if(i)j+=",";j+="{\"event\":"+jsonQuote(labels[i])+",\"count\":"+String(offSummary314.count[i]);
  j+=",\"first_ms\":"+(offSummary314.count[i]?uptimeText(offSummary314.first[i]):String("null"));
  j+=",\"last_ms\":"+(offSummary314.count[i]?uptimeText(offSummary314.last[i]):String("null"))+"}";}
 j+="]},\"incidents\":[";
 for(uint8_t i=0;i<incidents314.count;i++){if(i)j+=",";const auto&e=incidents314.at(i);
  j+="{\"event\":"+jsonQuote(e.code)+",\"first_ms\":"+uptimeText(e.first)+",\"last_ms\":"+uptimeText(e.last)+",\"repeats\":"+String(e.repeats)+"}";}
 j+="],\"lamps\":{";
 const bool profileKnown=clockTrusted&&cielo96::profileValid(profile);const int minute=profileKnown?minuteOfDay():0;
 for(uint8_t d=0;d<2;d++){
  if(d)j+=",";const auto& b=bleClass314[d];const auto& v=delivery314[d];
  j+=jsonQuote(d?"chihiros":"pez_verde")+":{\"ble\":{\"first_operation_slow\":"+String(b.startupSlow);
  j+=",\"reconnect_slow\":"+String(b.reconnectSlow)+",\"stable_link_slow\":"+String(b.stableSlow);
  j+=",\"slow_completed_ok\":"+String(b.recoveredSlow)+",\"slow_completed_failed\":"+String(b.failedSlow);
  j+=",\"matched_soft_timeouts_recovered\":"+String(b.matchedSoftTimeoutOk)+",\"matched_soft_timeouts_failed\":"+String(b.matchedSoftTimeoutFailed);
  j+=",\"recent_repeated_stable_slow\":"+String(b.recentWarning(now)?"true":"false")+"}";
  const auto expected=profileKnown?profileCurrent317(d):Levels{};
  const auto before=profileKnown?profileLevels314(d,(minute+1435)%1440):Levels{};
  const auto after=profileKnown?profileLevels314(d,(minute+5)%1440):Levels{};
  const bool applicable=profileControl314(d)&&v.hasAck&&v.ackApplicable;
  j+=",\"phase\":"+jsonQuote(profileKnown?phase(before,expected,after,d==0):"UNKNOWN");
  j+=",\"expected_profile\":"+(profileKnown?levelsJson314(expected,d):String("null"));
  j+=",\"profile_control_applicable\":"+String(profileControl314(d)?"true":"false");
  j+=",\"last_dispatched\":"+(v.hasSent?levelsJson314(v.sent,d):String("null"));
  j+=",\"last_dispatched_sequence\":"+(v.hasSent?String(v.sequence):String("null"));
  j+=",\"last_gatt_accepted\":"+(v.hasAck?levelsJson314(v.ack,d):String("null"));
  j+=",\"last_gatt_sequence\":"+(v.hasAck?String(v.ackSeq):String("null"));
  j+=",\"last_gatt_age_ms\":"+(v.hasAck?uptimeText(now-v.ackAt):String("null"));
  j+=",\"matches_current_profile\":"+(applicable?String(equivalent(expected,v.ack,d==0)?"true":"false"):String("null"));
  j+=",\"dispatch_to_gatt_ms\":"+(v.count?String(v.lastMs):String("null"));
  j+=",\"dispatch_to_gatt_max_ms\":"+(v.count?String(v.maxMs):String("null"));
  j+=",\"submission_to_gatt_ms\":"+(v.lastTotalKnown?String(v.lastTotalMs):String("null"));
  j+=",\"submission_to_gatt_max_ms\":"+(v.lastTotalKnown?String(v.maxTotalMs):String("null"));
  j+=",\"observed_mismatch_ms\":"+(applicable&&mismatchSince314[d]?uptimeText(now-mismatchSince314[d]):String("null"));
  j+=",\"max_resolved_mismatch_ms\":"+uptimeText(maxMismatch314[d]);
  j+=",\"lit_profile_samples\":"+String(profileLitSamples314[d])+",\"off_profile_samples\":"+String(profileOffSamples314[d])+"}";
 }
 j+="},\"profile_unknown_samples\":"+String(profileUnknownSamples314);
 j+=",\"queue_expired_total\":"+String(queue.metrics().expired)+",\"queue_superseded_total\":"+String(queue.metrics().superseded);
 j+=",\"delivery_scope\":\"MATCHED_GATT_NOT_OPTICAL; SUBMISSION_TO_RESULT_INCLUDES_QUEUE_AND_RETRIES; MISMATCH_SAMPLED_5S_NOT_MISSED_UPDATES\"}";
}
struct ReportSink315 {
 uint32_t start=millis();
 bool send(const String& data){if(millis()-start>=10000UL||!srv.client().connected())return false;srv.sendContent(data);return millis()-start<10000UL&&srv.client().connected();}
};
static void diagnosticJson(){
 const uint32_t reportStart=millis();
 const bool reportClockTrusted=clockEvidenceTrusted();const uint32_t reportEpoch=reportClockTrusted?uint32_t(time(nullptr)):0;
 const String nonce=srv.arg("nonce");
 if(srv.hasArg("nonce")&&!cielo96::report315::validNonce(nonce.c_str())){fail(400,"Identificador de informe invalido");return;}
 char reportId[64];snprintf(reportId,sizeof(reportId),"%lu-%lu-%08lx",(unsigned long)(previousBootCount+1),(unsigned long)++reportSequence315,(unsigned long)esp_random());
 const auto&m=queue.metrics();bool wifi=WiFi.status()==WL_CONNECTED;
 uint32_t freeMem=heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
 uint32_t minimum=heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
 uint32_t largest=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
 bool badReset=abnormalReset(esp_reset_reason());
 bool workerUnavailable=bleReady && (cielo96::ble_worker_snapshot().heartbeat_age_ms>45000UL);
 bool critical=currentCritical(); // Los errores BLE ya recuperados son historicos.
 bool historical=badReset||m.soft_timeouts||bleSlowCount||savedFailures||bleResultErrors;
 // Stream bounded chunks; never allocate the full report in one String.
 ReportSink315 sink;cielo96::report315::Writer<String,ReportSink315> j(sink);
 if(!j.begin()){++reportFailed315;fail(503,"Memoria insuficiente para el informe");return;}
 ++httpCount;
 if(srv.hasArg("download"))srv.sendHeader("Content-Disposition",srv.hasArg("share")?String("attachment; filename=\"CIELO_INFORME_COMPARTIBLE.json\""):String("attachment; filename=\"CIELO_INFORME_MAESTRO_")+reportId+".json\"");
 srv.sendHeader("Cache-Control","no-store, no-cache, must-revalidate, max-age=0");
 srv.sendHeader("Pragma","no-cache");srv.sendHeader("Expires","0");
 srv.setContentLength(CONTENT_LENGTH_UNKNOWN);srv.send(200,"application/json; charset=utf-8","");
 j+="{\"schema\":\"iwagumi-cielo-96-diagnostico-v3\",\"firmware\":"+jsonQuote(VERSION)+",\"generated_at\":"+jsonQuote(reportClockTrusted?dateTimeAt(reportEpoch):String("Hora pendiente de sincronizacion"));
 j+=",\"report_id\":"+jsonQuote(reportId)+",\"request_nonce\":"+(nonce.length()?jsonQuote(nonce):String("null"));
 j+=",\"boot_id\":"+String(previousBootCount+1);
 j+=",\"generated_epoch\":"+(reportClockTrusted?String(reportEpoch):String("null"));
 j+=",\"share_safe\":"+String(srv.hasArg("share")?"true":"false");
 j+=",\"uptime_sec\":"+String(uptimeSeconds())+",\"uptime_ms_64\":"+uptimeText(uptimeMillis64())+",\"status\":"+
  jsonQuote(critical?"incidencia_actual":historical?"avisos_historicos":"sin_avisos_actuales");
 j+=",\"alerts\":{\"current_critical\":"+String(critical?"true":"false");
 j+=",\"pv_control_critical\":"+String(lampControlCritical(0)?"true":"false")+",\"ch_control_critical\":"+String(lampControlCritical(1)?"true":"false");
 j+=",\"profile_fallback_suspected\":"+String(profileFallbackSuspected?"true":"false");
 j+=",\"historical_soft_timeouts\":"+String(m.soft_timeouts);
 j+=",\"historical_slow_calls\":"+String(bleSlowCount);
 j+=",\"historical_persistent_faults\":"+String(savedFailures);
 j+=",\"meaning\":\"Los avisos historicos no significan que la luz haya fallado ahora\"}";
 j+=",\"pilot\":{\"ble_start_requires_button\":false,\"ble_start_attempted\":"+String(blePilotAttempted?"true":"false")+",\"rescue_read_only\":"+String(rescueOpen?"true":"false")+",\"rescue_seconds\":"+String(rescueOpen?(rescueUntil-millis())/1000UL:0)+",\"private_ap_active\":"+String(apProtected?"true":"false")+"}";
 j+=",\"system\":{\"reset_reason\":"+String((unsigned)esp_reset_reason())+",\"reset_reason_name\":"+jsonQuote(resetReasonName(esp_reset_reason()))+",\"abnormal_reset\":"+String(badReset?"true":"false")+",\"boot_marked_healthy\":"+String(currentBootMarkedHealthy?"true":"false")+",\"watchdog_active\":null";
 j+=",\"ble_recovery\":{\"enabled\":true,\"stall_limit_ms\":120000,\"restart_limit\":2,\"rearm_healthy_ms\":1800000";
 j+=",\"attempts\":"+String(bleRecoveryRtc.attempts)+",\"exhausted\":"+String(bleRecoveryExhausted?"true":"false");
 j+=",\"recovered_boot\":"+String(bleRecoveryBoot?"true":"false")+",\"pv_off_interlock\":"+String(bleRecoveryBootPvSafe?"true":"false");
 j+=",\"last_phase\":"+jsonQuote(cielo96::ble_worker_phase_name(bleRecoveryRtc.phase))+",\"last_device\":"+String(bleRecoveryRtc.device);
 j+=",\"transport\":\"BLUEDROID_2_0_17_BOUNDED\",\"connection_timeout_ms\":8000";
 j+=",\"last_stall_epoch\":"+String(bleRecoveryRtc.epoch);
 j+=",\"last_stall_ms\":"+String(bleRecoveryRtc.age_ms)+",\"optical_confirmation\":false}";
 j+=",\"loop_stack_bytes\":"+String(CIELO_LOOP_STACK_BYTES);
 j+=",\"loop_stack_min_free_bytes\":"+String(uxTaskGetStackHighWaterMark(nullptr));
 j+=",\"heap_free\":"+String(freeMem)+",\"heap_minimum\":"+String(minimum)+",\"largest_heap_block\":"+String(largest);
 j+=",\"heap_largest_block_min_15m_samples\":"+(largestHeapBlockSamples15m?String(largestHeapBlockMin15m):String("null"));
 j+=",\"heap_largest_block_samples_15m\":"+String(largestHeapBlockSamples15m);
 j+=",\"heap_largest_block_sampling_scope\":\"MINIMUM_SINCE_BOOT_SAMPLED_EVERY_15_MIN\"";
 j+=",\"heap_metric\":\"MALLOC_CAP_INTERNAL\",\"fragmentation_pct\":"+(freeMem?String(cielo96::diag::fragmentationPct(freeMem,largest)):String("null"));
 j+=",\"fragmentation_definition\":\"100 x (1 - largest_free_block / free_heap), solo estimacion\"";
 j+=",\"filesystem_ok\":"+String(curveFs.ready()?"true":"false")+",\"filesystem_errors\":null,\"filesystem_error_counter_available\":false,\"filesystem_ok_scope\":\"CURVE_BACKEND_MOUNTED_READY_NOT_FULL_FS_CHECK\"";
 j+=",\"boot_count\":"+String(previousBootCount+1)+",\"previous_boot_marked_clean\":"+String(priorBootClean?"true":"false");
 j+=",\"last_phase\":"+jsonQuote(tracePhaseName(rtcTrace.phase));
 j+=",\"previous_reset_phase_valid\":"+String(lastResetTraceValid?"true":"false");
 j+=",\"previous_reset_phase\":"+jsonQuote(lastResetTraceValid?tracePhaseName(lastResetTracePhase):"NO_DISPONIBLE");
 j+=",\"previous_reset_phase_is_hint_only\":true";
 j+=",\"persistent_fault_count\":"+String(savedFailures)+",\"prior_fault_type\":"+jsonQuote(priorEvent);
 j+=",\"prior_fault_detail\":"+(srv.hasArg("share")?String("null"):jsonQuote(priorEventDetail))+"}";
 j+=",\"boot_timing\":{\"ble_start_ms\":"+(bootBleStartMs?String(bootBleStartMs):String("null"));
 j+=",\"base_healthy_ms\":"+(bootBaseHealthyMs?String(bootBaseHealthyMs):String("null"));
 j+=",\"curves_resume_ms\":"+(bootCurvesResumeMs?String(bootCurvesResumeMs):String("null"));
 j+=",\"first_pv_gatt_ms\":"+(bootFirstGattMs[0]?String(bootFirstGattMs[0]):String("null"));
 j+=",\"first_ch_gatt_ms\":"+(bootFirstGattMs[1]?String(bootFirstGattMs[1]):String("null"));
 j+=",\"scope\":\"CURRENT_BOOT_MILLIS_NON_OPTICAL\"}";
 j+=",\"network\":{\"home_wifi_connected\":"+String(wifi?"true":"false")+",\"ap_enabled\":"+String(wifiApOn?"true":"false");
 j+=",\"wifi_disconnects\":"+String(wifiDisconnects)+",\"wifi_connection_attempts\":"+String(wifiFailures)+",\"wifi_rssi_dbm\":"+String(wifi?WiFi.RSSI():0);
 j+=",\"wifi_modem_sleep\":"+jsonQuote(wifiSleepName())+",\"wifi_ble_coex_ready\":"+String(wifiCoexistReady()?"true":"false")+"}";
 j+=",\"lighting\":{\"natural_v4\":"+cieloModeJson();
 j+=",\"pez_verde\":{\"mode\":"+jsonQuote(cieloPvRun?"NATURAL_V4_CIELO":pezManual?"manual":"programa")+",\"tx_batches\":"+String(devices[0].completed);
 j+=",\"tx_frames\":"+String(devices[0].write_calls)+",\"errors\":"+String(devices[0].errors)+"},\"chihiros\":{\"cielo_night_enabled\":"+String(cieloChRun?"true":"false");
 j+=",\"ble_active\":"+String(bleReady?"true":"false")+",\"auto_restore_pending\":"+String(chiAutoPending?"true":"false")+",\"tx_frames\":"+String(devices[1].write_calls)+",\"errors\":"+String(devices[1].errors)+"}}";
 j+=",\"bluetooth\":{\"worker_heartbeat_age_ms\":"+String(cielo96::ble_worker_snapshot().heartbeat_age_ms);
 for(uint8_t linkIndex=0;linkIndex<2;linkIndex++){
  const auto link=cielo96::ble_link_status(linkIndex);
  j+=",\"link_";
  j+=linkIndex?"chihiros":"pez_verde";
  j+="\":{\"connected\":"+String(link.connected?"true":"false");
  j+=",\"idle_released\":"+String(link.idle_released?"true":"false");
  j+=",\"connection_pending\":"+String(link.connection_pending?"true":"false");
  j+=",\"pending_age_ms\":"+String(link.pending_age_ms);
  j+=",\"released_to_app\":"+String(link.released_to_app?"true":"false");
  j+=",\"release_count\":"+String(link.release_count);
   j+=",\"unexpected_disconnects\":"+String(link.unexpected_disconnects);
   j+=",\"last_unexpected_ms\":"+String(link.last_unexpected_ms);
   j+=",\"sdk_connect_stage\":"+String(link.sdk_connect_stage);
   j+=",\"sdk_last_esp_error\":"+String(link.sdk_last_esp_error)+"}";
 }
 j+=",\"queued\":"+String(m.submitted)+",\"queued_total_is_submitted\":true";
 j+=",\"queue_depth\":"+String((queue.pending(cielo::ble::Device::PezVerde)?1:0)+(queue.pending(cielo::ble::Device::Chihiros)?1:0));
 j+=",\"worker_queue_depth\":"+String(cielo96::ble_request_queue_depth());
 j+=",\"in_flight\":"+String(queue.busy()?"true":"false");
 j+=",\"superseded\":"+String(m.superseded)+",\"failed\":"+String(m.failed);
 j+=",\"timeouts\":"+String(m.soft_timeouts)+",\"retries\":"+String(m.retries)+",\"max_call_ms\":"+String(bleDurationMax);
 j+=",\"slow_calls\":"+String(bleSlowCount);
 j+=",\"per_device\":{\"pez_verde\":{\"operations\":"+String(devices[0].completed)+",\"gatt_ok\":"+String(devices[0].gatt_ok)+",\"write_calls\":"+String(devices[0].write_calls)+",\"errors\":"+String(devices[0].errors)+",\"slow_calls\":"+String(devices[0].slow)+",\"last_ms\":"+String(devices[0].last_ms)+",\"max_ms\":"+String(devices[0].max_ms)+"}";
 j+=",\"chihiros\":{\"operations\":"+String(devices[1].completed)+",\"gatt_ok\":"+String(devices[1].gatt_ok)+",\"write_calls\":"+String(devices[1].write_calls)+",\"errors\":"+String(devices[1].errors)+",\"slow_calls\":"+String(devices[1].slow)+",\"last_ms\":"+String(devices[1].last_ms)+",\"max_ms\":"+String(devices[1].max_ms)+"}}";
 j+=",\"p95_ms\":{\"pez_verde\":"+(cielo96::diag::canReportP95(latencyCount[0])?String(latencyP95(0)):String("null"));
 j+=",\"chihiros\":"+(cielo96::diag::canReportP95(latencyCount[1])?String(latencyP95(1)):String("null"))+"}";
 j+=",\"p95_min_samples\":10,\"latency_samples\":{\"pez_verde\":"+String(latencyCount[0])+",\"chihiros\":"+String(latencyCount[1])+"}";
 j+=",\"p95_window\":{\"scope\":\"LAST_COMPLETED_OPERATIONS\",\"capacity\":32,\"pez_verde_samples\":"+String(cielo96::evidence::windowSamples(latencyCount[0]))+",\"chihiros_samples\":"+String(cielo96::evidence::windowSamples(latencyCount[1]))+",\"latency_samples_scope\":\"TOTAL_THIS_BOOT\"}";
 j+=",\"operation_breakdown_last\":{";
 for(uint8_t d=0;d<2;d++){
  if(d)j+=",";
  const auto& v=lastBleSpan[d];
  const uint32_t attributed=v.discovery_ms+v.connect_ms+v.service_ms+
    v.characteristic_ms+v.write_ms+v.pacing_ms;
  j+=jsonQuote(d?"chihiros":"pez_verde")+":{\"completed_ms\":"+String(v.duration_ms);
  j+=",\"discovery_ms\":"+String(v.discovery_ms)+",\"connect_ms\":"+String(v.connect_ms);
  j+=",\"service_ms\":"+String(v.service_ms)+",\"characteristic_ms\":"+String(v.characteristic_ms);
  j+=",\"write_ms\":"+String(v.write_ms)+",\"pacing_ms\":"+String(v.pacing_ms);
  j+=",\"unattributed_ms\":"+String(v.duration_ms>attributed?v.duration_ms-attributed:0);
  j+=",\"cold_scan_slow_operations\":"+String(bleColdDiscoverySlow[d]);
  j+=",\"warm_slow_operations\":"+String(bleWarmSlow[d])+"}";
 }j+="}";
 j+=",\"phase_timing_ms\":{";
 for(uint8_t i=0;i<2;i++){
  const auto x=cielo96::ble_transport_stats(i);if(i)j+=",";
  j+=jsonQuote(i?"chihiros":"pez_verde")+":{\"connect\":{\"count\":"+String(x.connect_count)+",\"failed\":"+String(x.connect_failed)+",\"last_ms\":"+String(x.connect_last_ms)+",\"max_ms\":"+String(x.connect_max_ms)+",\"timeout_count\":"+String(x.connect_timeouts)+",\"last_stack_error\":"+String(x.last_stack_error)+"}";
  j+=",\"write\":{\"count\":"+String(x.write_count)+",\"failed\":"+String(x.write_failed)+",\"last_ms\":"+String(x.write_last_ms)+",\"max_ms\":"+String(x.write_max_ms)+"}";
  j+=",\"disconnect\":{\"count\":"+String(x.disconnect_count)+",\"last_ms\":"+String(x.disconnect_last_ms)+",\"max_ms\":"+String(x.disconnect_max_ms)+"}}";
 }j+="}";
 const auto blockageSnapshot=cielo96::ble_blockage_snapshot();
 const auto blockage=cielo96::blockage::classify({
  blockageSnapshot.worker.phase,blockageSnapshot.worker.device,
  blockageSnapshot.worker.heartbeat_age_ms,blockageSnapshot.worker.phase_age_ms,
  blockageSnapshot.pending_pv_age_ms,blockageSnapshot.pending_ch_age_ms});
 j+=",\"blockage_diagnostic\":{\"kind\":"+jsonQuote(cielo96::blockage::name(blockage.primary));
 j+=",\"sdk_connect_pending\":"+String(blockage.sdk_pending?"true":"false");
 j+=",\"pending_device\":"+String(blockage.pending_device);
 j+=",\"pending_age_ms\":"+String(blockage.pending_age_ms);
 j+=",\"gatt_discovery_wait\":"+String(blockage.discovery_wait?"true":"false");
 j+=",\"worker_unresponsive\":"+String(blockage.worker_unresponsive?"true":"false");
 j+=",\"actual_worker_heartbeat_age_ms\":"+String(blockageSnapshot.worker.heartbeat_age_ms);
 j+=",\"actual_worker_phase_age_ms\":"+String(blockageSnapshot.worker.phase_age_ms);
 j+=",\"phase_is_inference\":true,\"selective_ch_hold\":"+String(chSelectiveHold?"true":"false");
 j+=",\"selective_ch_episodes\":"+String(chSelectiveEpisodes);
 j+=",\"rescue_fallback_at_ms\":300000,\"policy\":\"SAFE_CH_SDK_PENDING_ONLY\"}";
 const auto workerSnap=cielo96::ble_worker_snapshot();
 const auto phaseTrace=cielo96::ble_phase_history();
 j+=",\"phase_trace\":{\"volatile\":true,\"count\":"+String(phaseTrace.count)+",\"events\":[";
 for(uint8_t k=0;k<phaseTrace.count;k++){
  if(k)j+=",";
  const auto&e=phaseTrace.events[k];
  j+="["+String(e.ordinal)+","+String(e.at_ms)+","+String(e.device)+","+
     jsonQuote(cielo96::ble_worker_phase_name(e.phase))+"]";
 }
 j+="]}";
 j+=",\"previous_recovery_phase_trace\":{\"available\":"+String(priorBleRtcTraceValid?"true":"false");
 j+=",\"source\":\"RTC_SOFTWARE_RESTART\",\"boot_id\":"+String(priorBleRtcTraceValid?bleRtcPhaseTrace.boot:0);
 j+=",\"events\":[";
 if(priorBleRtcTraceValid)for(uint32_t i=0;i<bleRtcPhaseTrace.count;i++){
  if(i)j+=",";
  j+="["+String(bleRtcPhaseTrace.ordinal[i])+","+String(bleRtcPhaseTrace.at_ms[i])+","+
    String(bleRtcPhaseTrace.device[i])+","+
    jsonQuote(cielo96::ble_worker_phase_name(bleRtcPhaseTrace.phase[i]))+"]";
 }
 j+="]}";
 j+=",\"stale_custom_resume_responses\":"+String(customStaleResponses);
 j+=",\"ble_callbacks\":{";
 for(uint8_t dev=0;dev<2;dev++){
  if(dev)j+=",";
  const auto callbacks=cielo96::ble_callback_stats(dev);
  j+=jsonQuote(dev?"chihiros":"pez_verde")+":{\"connect\":"+String(callbacks.on_connect);
  j+=",\"disconnect\":"+String(callbacks.on_disconnect);
  j+=",\"last_connect_ms\":"+String(callbacks.last_connect_ms);
  j+=",\"last_disconnect_ms\":"+String(callbacks.last_disconnect_ms)+"}";
 }
 j+="}";
 j+=",\"pv_day_recovery\":{\"pending\":"+String(pvDayRecoveryPending?"true":"false");
 j+=",\"attempts\":"+String(pvDayRecoveryAttempts);
 j+=",\"gatt_ok\":"+String(pvDayRecoveryGattOk);
 j+=",\"started_at_ms\":"+String(pvDayRecoveryStarted);
 j+=",\"optical_verified\":false}";
 j+=",\"worker_phase\":"+jsonQuote(cielo96::ble_worker_phase_name(workerSnap.phase));
 j+=",\"worker_phase_age_ms\":"+String(workerSnap.phase_age_ms);
 j+=",\"worker_device\":"+String(workerSnap.device);
 j+=",\"worker_unresponsive\":"+String(workerUnavailable?"true":"false");
 j+=",\"note\":\"La escritura GATT completada no garantiza recepcion optica\"}";
 const bool bleAlive=bleReady&&!workerUnavailable;
 auto pvLevel=cielo96::diag::link(bleReady,bleAlive,devices[0].completed>0,
   bleCommunicationRecent(0)||pvWaitingOffCheck(),pvOffObligation&&pvSafety!=PvSafetyState::OffGattOk);
 auto chLevel=cielo96::diag::link(bleReady,bleAlive,devices[1].completed>0,
   bleCommunicationRecent(1),cieloChReturnPending||cieloChAwaitResponse);
 if(pvOffObligation&&pvOffFailures>=3)pvLevel=cielo96::diag::Level::Error;
 if(!pvControlDesired&&!cieloPvRun&&!pvOffObligation)pvLevel=cielo96::diag::Level::NotTested;
 if(!cieloChRun&&!cieloChReturnPending&&!cieloChAwaitResponse)chLevel=cieloAlwaysOn?cielo96::diag::Level::Warning:cielo96::diag::Level::NotTested;
 if(lampControlCritical(0))pvLevel=cielo96::diag::Level::Error;
 if(lampControlCritical(1))chLevel=cielo96::diag::Level::Error;
 j+=",\"professional\":{\"levels\":{\"correct\":\"CORRECTO\",\"failed\":\"FALLO\",\"warning\":\"ADVERTENCIA\",\"not_tested\":\"NO_PROBADO\",\"no_data\":\"SIN_DATOS\"}";
 j+=",\"wifi\":"+jsonQuote(wifi?"CORRECTO":"FALLO");
 j+=",\"clock\":"+jsonQuote(clockEvidenceTrusted()?"CORRECTO":"SIN_DATOS");
 j+=",\"pez_verde\":"+jsonQuote(cielo96::diag::name(pvLevel));
 j+=",\"chihiros\":"+jsonQuote(cielo96::diag::name(chLevel));
 j+=",\"optical_feedback\":\"NO_PROBADO\"";
 j+=",\"power_off\":{\"required\":"+String(pvOffObligation?"true":"false");
 j+=",\"scheduled\":"+String(pvOffScheduled)+",\"ble_attempts\":"+String(pvOffAttempts);
 j+=",\"failed_attempts\":"+String(pvOffFailures);
 j+=",\"failed_attempts_scope\":\"CONSECUTIVE\",\"failed_results_total\":"+String(pvOffFailedResults315)+",\"queue_rejects_total\":"+String(pvOffQueueRejects315);
 j+=",\"last_attempt_uptime_ms\":"+(pvOffLastTry?String(pvOffLastTry):String("null"));
 j+=",\"last_gatt_ok_uptime_ms\":"+(pvOffLastGatt?String(pvOffLastGatt):String("null"));
 j+=",\"gatt_status\":"+jsonQuote(pvOffLastGatt?"GATT_ACEPTADO":"NO_PROBADO");
 j+=",\"optically_off\":null,\"reason\":\"Una escritura GATT no mide la luz real\"}}";
 j+=",\"work_light\":"+workLightJson();
 j+=",\"wifi_config\":"+wifiConfigJson();
 j+=",\"curves\":{\"generation\":"+String(profile.generation)+",\"points_pv\":"+String(profile.pvCount);
 j+=",\"wire_checksum_algorithm\":\"fnv1a32\",\"wire_checksum\":"+jsonQuote(profileWireChecksum());
 j+=",\"content_valid\":"+String(cielo96::curves::curveValid(profile)?"true":"false");
 j+=",\"points_ch\":"+String(profile.chCount)+",\"recovery_defaults\":"+String(profileRecovery?"true":"false")+",\"last_error\":"+jsonQuote(lastBackupError)+"}";
 // nvs_get_stats consulta metadatos, sin escribir ni ejecutar limpieza.
 nvs_stats_t nvsStats{};
 const esp_err_t nvsStatsResult=nvs_get_stats("nvs",&nvsStats);
 j+=",\"nvs_diagnostics\":{\"stats_error\":"+String((int)nvsStatsResult);
 j+=",\"stats_available\":"+String(nvsStatsResult==ESP_OK?"true":"false");
 if(nvsStatsResult==ESP_OK){
  j+=",\"used_entries\":"+String(nvsStats.used_entries);
  j+=",\"free_entries\":"+String(nvsStats.free_entries);
  j+=",\"total_entries\":"+String(nvsStats.total_entries);
  j+=",\"namespace_count\":"+String(nvsStats.namespace_count);
 }
 j+=",\"last_curve_slot\":"+jsonQuote(lastCurveNvsSlot);
 j+=",\"last_curve_bytes_requested\":"+String(lastCurveNvsRequested);
 j+=",\"last_curve_bytes_written\":"+String(lastCurveNvsWritten);
 j+=",\"curve_write_failures_this_boot\":"+String(curveNvsFailedAttempts);
 j+=",\"last_curve_error_code\":"+String((int)lastCurveNvsErr);
 j+=",\"last_curve_error_name\":"+jsonQuote(esp_err_to_name(lastCurveNvsErr));
 j+=",\"last_curve_stage\":"+jsonQuote(lastCurveNvsStage);
 j+=",\"last_curve_failure\":"+jsonQuote(cielo96::nvssafe::message(lastCurveNvsFailure));
 j+=",\"last_curve_stats_error\":"+String((int)lastCurveNvsStatsErr);
 j+=",\"last_curve_free_entries_before\":"+String(lastCurveNvsFreeBefore);
 j+=",\"last_curve_min_entries_required\":"+String(lastCurveNvsMinRequired);
 j+=",\"last_curve_request_unchanged\":"+String(lastCurveRequestUnchanged?"true":"false");
 j+=",\"unchanged_curve_saves_skipped\":"+String(curveUnchangedSavesSkipped);
 j+=",\"curve_set_blob_api_attempts\":"+String(curveNvsSetAttempts);
 j+=",\"restart_blob_api_attempts\":"+String(restartWrites.attempts)+",\"restart_blob_api_accepted\":"+String(restartWrites.accepted);
 j+=",\"diagnostic_blob_api_attempts\":"+String(diagnosticWrites.attempts)+",\"diagnostic_blob_api_accepted\":"+String(diagnosticWrites.accepted);
 j+=",\"journal_blob_bytes_requested\":"+String(restartWrites.requested+diagnosticWrites.requested);
 j+=",\"journal_blob_bytes_accepted\":"+String(restartWrites.acceptedBytes+diagnosticWrites.acceptedBytes);
 j+=",\"write_counter_scope\":\"CURRENT_BOOT_JOURNAL_AND_CURVE_API_NOT_PHYSICAL_FLASH_WRITES\"";
 j+=",\"space_preflight_note\":\"LOWER_BOUND_NOT_GUARANTEE\",\"inactive_slot_required\":true";
 j+=",\"gc_workspace_entries\":126";
 j+=",\"diagnostic_reserve_entries\":"+String(activeDiagnosticReserve());
 j+=",\"diagnostic_reserve_policy\":"+jsonQuote(curveFs.ready()&&curveFs.isLittlefs()?"LITTLEFS_ACTIVE":"LEGACY_CURVE_RESERVE");
 j+=",\"recovery_attempted\":"+String(lastCurveTransaction.recoveryAttempted?"true":"false");
 j+=",\"inactive_slot_reclaimed\":"+String(lastCurveTransaction.inactiveReclaimed?"true":"false");
 j+=",\"initial_write_error\":"+String(lastCurveTransaction.initialWriteError);
 j+=",\"write_accepted\":"+String(lastCurveTransaction.writeAccepted?"true":"false");
 j+=",\"write_may_have_persisted\":"+String(lastCurveTransaction.writeMayHavePersisted?"true":"false");
 j+=",\"transaction_backend\":\"NVS_LEGACY\",\"save_verification_applicable\":"+String(!curveFs.ready()&&curveFs.allowNvsWrites()?"true":"false");
 j+=",\"save_verified\":"+(!curveFs.ready()&&curveFs.allowNvsWrites()?String(lastCurveTransaction.verified?"true":"false"):String("null"));
 j+=",\"curve_slots\":"+curveNvsSlotsJson();
 j+=",\"diag_writes_skipped_low_space\":"+String(diagWritesSkippedForSpace);
 j+=",\"restart_writes_skipped_low_space\":"+String(restartWritesSkippedForSpace)+"}";
 j+=",\"curve_storage\":{\"backend\":"+jsonQuote(curveFs.backend());
 j+=",\"loaded_backend\":"+jsonQuote(loadedCurveBackend);
 j+=",\"last_known_lfs_generation\":"+(knownProfileGeneration?String(knownProfileGeneration):String("null"));
 j+=",\"profile_checkpoint_write_failed\":"+String(profileCheckpointWriteFailed?"true":"false");
 j+=",\"profile_fallback_suspected\":"+String(profileFallbackSuspected?"true":"false");
 j+=",\"fs_available\":"+String(curveFs.ready()?"true":"false");
 j+=",\"fs_status\":"+jsonQuote(curveFs.status());
 j+=",\"fs_error\":"+jsonQuote(curveFs.error());
 j+=",\"raw_probe_state\":"+jsonQuote(curveFs.rawState());
 j+=",\"raw_read_error_code\":"+String(curveFs.rawError());
 j+=",\"raw_bytes_read\":"+String(curveFs.rawBytesRead());
 j+=",\"first_non_ff_offset\":"+(curveFs.hasFirstData()?String(curveFs.firstDataOffset()):String("null"));
 j+=",\"partition_address\":"+String(curveFs.partitionAddress())+",\"partition_bytes\":"+String(curveFs.partitionSize());
 j+=",\"partition_encrypted\":"+String(curveFs.partitionEncrypted()?"true":"false");
 j+=",\"mount_error_code_available\":false,\"auto_format_allowed\":false";
 j+=",\"littlefs_readonly_probe\":{\"status\":"+jsonQuote(littlefsReadonly.status);
 j+=",\"driver_version\":"+jsonQuote(littlefsReadonly.driverVersion());
 j+=",\"signature_block0\":"+String(littlefsReadonly.signature0?"true":"false")+",\"signature_block1\":"+String(littlefsReadonly.signature1?"true":"false");
 j+=",\"mount_attempted\":"+String(littlefsReadonly.mountAttempted?"true":"false")+",\"verified\":"+String(littlefsReadonly.verified?"true":"false");
 j+=",\"signature_read_error\":"+String((int)littlefsReadonly.readError);
 j+=",\"mount_error\":"+(littlefsReadonly.mountAttempted?String((int)littlefsReadonly.mountError):String("null"));
 j+=",\"info_error\":"+String((int)littlefsReadonly.infoError)+",\"unmount_error\":"+String((int)littlefsReadonly.unmountError);
 j+=",\"total_bytes\":"+String(littlefsReadonly.totalBytes)+",\"used_bytes\":"+String(littlefsReadonly.usedBytes);
 j+=",\"retained_readonly_mount\":"+String(littlefsReadonly.retainedReadonlyMount?"true":"false");
 j+=",\"read_only\":true,\"format_if_mount_failed\":false,\"grow_on_mount\":false,\"curve_writes_enabled\":false}";
 j+=",\"curve_writes_enabled\":"+String(curveFs.writable()?"true":"false");
 j+=",\"nvs_curve_fallback_allowed\":"+String(curveFs.allowNvsWrites()?"true":"false");
 j+=",\"littlefs_write_backend\":{\"enabled\":"+String(curveFs.isLittlefs()&&curveFs.ready()?"true":"false");
 j+=",\"migration_attempted\":"+String(curveFs.little.migrationAttempted?"true":"false");
 j+=",\"migration_verified\":"+String(curveFs.little.migrationVerified?"true":"false");
 j+=",\"write_blocked\":"+String(curveFs.little.blocked()?"true":"false");
 j+=",\"mount_error\":"+String((int)curveFs.little.mountError);
 j+=",\"last_errno\":"+String(curveFs.little.lastErrno());
 j+=",\"last_stage\":"+jsonQuote(curveFs.little.stage());
 j+=",\"preserved_stages_last_attempt\":"+String(curveFs.little.preservedStages());
 j+=",\"staging_limit\":64,\"reserve_bytes\":32768,\"save_attempts\":"+String(curveFs.little.saveAttempts());
 j+=",\"verified_saves\":"+String(curveFs.little.verifiedSaves());
 j+=",\"create_exclusive_calls\":"+String(curveFs.little.createCalls());
 j+=",\"file_bytes_written\":"+String(curveFs.little.bytesWritten());
 j+=",\"fsync_calls\":"+String(curveFs.little.syncCalls());
 j+=",\"rename_calls\":"+String(curveFs.little.renameCalls());
 j+=",\"publication_uncertain\":"+String(curveFs.uncertain()?"true":"false");
 j+=",\"counter_scope\":\"CURRENT_BOOT_FILE_API_NOT_PHYSICAL_FLASH_WRITES\"}";
 j+=",\"last_fs_slot\":"+jsonQuote(curveFs.slot());
 j+=",\"last_fs_publish_completed\":"+String(curveFs.published()?"true":"false");
 j+=",\"fs_initialized_verified_blank\":"+String(curveFs.initializedFromBlank()?"true":"false");
 j+=",\"total_bytes\":"+String((uint32_t)curveFs.total());
 j+=",\"used_bytes\":"+String((uint32_t)curveFs.used());
 j+=",\"nvs_legacy_preserved\":"+String((lastCurveTransaction.inactiveReclaimed||lastCurveTransaction.writeMayHavePersisted)?"false":"true");
 j+=",\"active_nvs_slot_never_erased\":true,\"partition_table_unchanged\":true}";
 j+=",\"cadence\":"+cadenceJson();
 j+=",\"diagnostic_evidence\":"+diagnosticEvidenceJson();
 j+=",\"security\":{\"https_ready\":"+String("false")+",\"authentication\":\"NONE_LAN\",\"ota_signature\":\"NOT_REQUIRED_OWNER_REQUEST\"}";
 j+=",\"updates\":{\"ota_local_configured\":"+String(CIELO_ENABLE_OTA?"true":"false")+",\"ota_in_progress\":"+String(otaBusy?"true":"false");
 j+=",\"last_ota_message\":"+jsonQuote(lastOtaError);
 j+=",\"postboot_candidate_pending\":"+String(otaCandidateBoot?"true":"false");
 j+=",\"postboot_gatt_required\":"+String(otaCandidateNeedsGATT?"true":"false");
 j+=",\"postboot_gatt_pv\":"+String(cieloPvConfirmed>0?"true":"false");
 j+=",\"postboot_gatt_ch\":"+String(cieloChConfirmed>0?"true":"false");
 j+=",\"optical_verification\":\"NO_DISPONIBLE\",\"github_check\":\"NO_USADO\",\"cloud\":\"DESACTIVADA\"}";
 j+=",\"recovery\":{\"ap_ssid\":\"CIELO96-CONFIG\",\"ap_ip\":\"192.168.4.1\",\"password_location\":\"SERIAL_USB_LOCAL\",\"always_on\":true";
 j+=",\"running_partition\":"+jsonQuote(otaRunningPartition)+",\"next_update_partition\":"+jsonQuote(otaNextPartition);
 j+=",\"physical_ota_grant\":false,\"physical_ota_required\":false";
 j+=",\"ota_enabled\":"+String(CIELO_ENABLE_OTA?"true":"false")+"}";
 time_t currentEpoch=time(nullptr);
 struct tm clockLocal{};
 char clockOffset[8]="";
 if(clockEvidenceTrusted()){
  localtime_r(&currentEpoch,&clockLocal);
  strftime(clockOffset,sizeof(clockOffset),"%z",&clockLocal);
 }
 j+=",\"recent_restarts\":"+restartHistoryJson();
 j+=",\"daily_monitoring\":";cieloTrendJson(j);
 j+=",\"clock_diagnostics\":{\"epoch\":"+(clockEvidenceTrusted()?String((uint32_t)currentEpoch):String("null"));
 j+=",\"valid\":"+String(clockEvidenceTrusted()?"true":"false");
 j+=",\"timezone\":\"Europe/Madrid\",\"utc_offset\":"+jsonQuote(clockOffset);
 j+=",\"daylight_saving\":"+String(timeOK()&&clockLocal.tm_isdst>0?"true":"false");
 j+=",\"phone_sync_this_boot\":"+String(phoneSyncedThisBoot?"true":"false");
 j+=",\"ntp_sync_this_boot\":"+String(ntpSyncedThisBoot.load()?"true":"false");
 j+=",\"trusted_this_boot\":"+String(clockEvidenceTrusted()?"true":"false");
 j+=",\"trusted_source\":"+jsonQuote(ntpSyncedThisBoot.load()?"NTP":phoneSyncedThisBoot?"PHONE":rtcClockContinuityTrusted?"RTC_SOFTWARE_RESTART":"UNTRUSTED")+"}";
 j+=",\"lab\":"+(srv.hasArg("share")?String("null"):labJson());
 j+=",\"persistent_diagnostics\":{\"boot_history\":[";
 for(uint8_t i=0;i<bootHistoryCount;i++){
  uint8_t idx=(bootHistoryHead+8-bootHistoryCount+i)%8;
  if(i)j+=",";
  const auto &b=bootHistory[idx];
  j+="{\"boot_id\":"+String(b.id)+",\"reset_code\":"+String(b.cause);
  j+=",\"reset_name\":"+jsonQuote(resetReasonName((esp_reset_reason_t)b.cause));
  j+=",\"previous_clean\":"+String(b.previous_clean?"true":"false")+"}";
 }
 j+="],\"important_events\":[";
 for(uint8_t i=0;i<journal.count;i++){
  uint8_t idx=(journal.head+8-journal.count+i)%8;
  if(i)j+=",";
  const auto &e=journal.entries[idx];
  j+="{\"boot_id\":"+String(e.boot_id)+",\"utc_epoch\":"+(e.utc_epoch?String(e.utc_epoch):String("null"));
  j+=",\"event\":"+jsonQuote(e.code)+",\"repetitions\":"+String(e.repeats)+"}";
 }
 j+="],\"pending_nvs_write\":"+String(journalDirty?"true":"false");
 j+=",\"flash_policy\":\"NVS: 5 min normal, 30 min ante presion o fallo; historial LittleFS separado\"}";
 appendHealth314(j,critical,historical);
 j+=",\"event_retention\":\"36_RAM_16_INCIDENCIAS_RAM_8_NVS_OFF_AGREGADO\",\"events\":[";
 for(int i=0;i<eventCount;i++){
  int idx=(eventHead-eventCount+i+EVENT_MAX)%EVENT_MAX;
  if(i)j+=',';
  j+="{\"t_ms\":"+uptimeText(events[idx].elapsed)+",\"boot_id\":"+String(previousBootCount+1);
  j+=",\"event\":"+jsonQuote(events[idx].label)+",\"detail\":"+(srv.hasArg("share")?String("null"):jsonQuote(events[idx].detail))+"}";
 }
 j+="]";
 j+=",\"report_transport\":{\"mode\":\"CHUNKED_BOUNDED_BUFFER\",\"buffer_limit_bytes\":4096";
 j+=",\"previous_generated_and_sent\":"+String(reportCompleted315)+",\"previous_failed\":"+String(reportFailed315);
 j+=",\"previous_duration_ms\":"+String(reportLastMs315)+",\"previous_bytes\":"+String(reportLastBytes315);
 j+=",\"previous_heap_before_buffer_release_bytes\":"+String(reportLastHeapBeforeRelease315)+",\"previous_buffer_peak_bytes\":"+String(reportLastBufferPeak315);
 j+=",\"generation_ms\":"+String(millis()-reportStart)+",\"heap_during_bytes\":"+String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL))+"}";
 if(j.good()){char crc[9];snprintf(crc,sizeof(crc),"%08lx",(unsigned long)j.checksum());j+=",\"report_crc32\":"+jsonQuote(crc)+",\"report_complete\":true}";}
 if(j.flush()){srv.sendContent("");++reportCompleted315;reportLastMs315=millis()-reportStart;reportLastBytes315=j.bytes();reportLastBufferPeak315=j.peak();reportLastHeapBeforeRelease315=heap_caps_get_free_size(MALLOC_CAP_INTERNAL);}
 else{++reportFailed315;srv.client().stop();}
}
static void submitPv(cielo::PvValue p,uint32_t ttl=90000){
 if(!labTxEnabled()){lab.txBlocked++;record("LAB_TX_BLOQUEADA","Pez Verde: falta autorizacion");return;}
 if(!queue.submit(cielo::ble::Device::PezVerde,cielo::ble::Action::Apply,p.r,p.g,p.b,p.brightness,millis(),ttl))record("COLA_RECHAZADA","PV");
}
static void submitCh(cielo::ChiValue c,uint32_t ttl=90000){
 if(!labTxEnabled()){lab.txBlocked++;record("LAB_TX_BLOQUEADA","Chihiros: falta autorizacion");return;}
 if(!queue.submit(cielo::ble::Device::Chihiros,cielo::ble::Action::Apply,c.r,c.g,c.b,0,millis(),ttl))record("COLA_RECHAZADA","CH");
}
static void manualPv(){
 if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
    otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA preparando o instalando");
 if(!labTxEnabled() || srv.arg("lab_manual")!="1")return fail(423,"Laboratorio: habilita 90 segundos de transmisiones manuales");
 if(srv.arg("mode")=="auto"){pezManual=false;lastPvDesired=false;submitPv(desiredPv());return ok();}
 if(!timeOK())return fail(503,"Reloj aun sin sincronizar");
 unsigned a[4]{};const char* k[]={"r","g","b","bright"};
 for(int i=0;i<4;i++){if(!positiveInt(srv.arg(k[i]),a[i])||a[i]>(i==3?100:255))return fail(400,"RGB o brillo incorrecto");}
 pezManual=true;pezManualUntil=millis()+20000UL;
 submitPv({uint8_t(a[0]),uint8_t(a[1]),uint8_t(a[2]),uint8_t(a[3])},20000);record("PV_MANUAL","20 segundos");ok();
}
static void manualCh(){
 if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
    otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA preparando o instalando");
 if(!labTxEnabled() || srv.arg("lab_manual")!="1")return fail(423,"Laboratorio: habilita 90 segundos de transmisiones manuales");
 if(!timeOK())return fail(503,"Reloj aun sin sincronizar");
 unsigned a[3]{};const char* k[]={"r","g","b"};
 for(int i=0;i<3;i++){if(!positiveInt(srv.arg(k[i]),a[i])||a[i]>100)return fail(400,"Canal Chihiros incorrecto");}
 chiManual=true;chiManualUntil=millis()+8000UL;
 submitCh({uint8_t(a[0]),uint8_t(a[1]),uint8_t(a[2])},8000);record("CH_MANUAL","8 segundos");ok();
}
// Access is local and password-free, as requested by the owner.
// The rescue AP remains read-only; cross-origin web forms cannot issue commands.
static bool requireLocalRead(){
 if(!cielo96::security::localHost(srv.hostHeader().c_str(),WiFi.localIP().toString().c_str(),"192.168.4.1")){
  fail(403,"Utiliza la IP del ATOM o iwagumi-cielo96.local");return false;
 }
 return true;
}
static bool requirePrivateRead(){return requireLocalRead();}
static bool requireAdminWrite(){
 if(!requireLocalRead())return false;
 if(rescueOpen){fail(403,"Rescate es solo lectura");return false;}
 if(!cielo96::security::sameLanOrigin(srv.header("Origin").c_str(),srv.hostHeader().c_str()) ||
    !cielo96::security::safeFetchSite(srv.header("Sec-Fetch-Site").c_str())){
  fail(403,"Abre CIELO directamente desde su direccion local");return false;
 }
 return true;
}
static void profileCheckpointTick(){
 // Only checkpoint a verified LittleFS profile; preserve both legacy slots.
 if(!currentBootMarkedHealthy||otaCandidateBoot||otaBusy||otaTxn.phase!=OtaPhase::Idle||
    strcmp(loadedCurveBackend,"LITTLEFS_AB")!=0||!curveFs.writable()||!cielo96::curves::curveValid(profile))return;
 if(cielo96::r313::olderThanKnown(profile.generation,knownProfileGeneration))return;
 if(profileFallbackSuspected)profileFallbackSuspected=false;
 if(profile.generation==knownProfileGeneration)return;
 const uint32_t now=millis();
 if(profileCheckpointAttempted&&uint32_t(now-profileCheckpointLastTry)<300000UL)return;
 profileCheckpointAttempted=true;profileCheckpointLastTry=now;
 if(curveSaveInProgress||nvsPreserveCurveHeadroom()){profileCheckpointWriteFailed=true;return;}
 if(prefs.putUInt("lfs_gen",profile.generation)==sizeof(uint32_t)&&prefs.getUInt("lfs_gen",0)==profile.generation){
  knownProfileGeneration=profile.generation;profileCheckpointWriteFailed=false;
 }else profileCheckpointWriteFailed=true;
}
static void physicalButtonTask(){
 const uint32_t now=millis();
 const bool held=digitalRead(ATOMS3_BUTTON_GPIO)==LOW;
 if(held && !buttonDownAt){buttonDownAt=now;physicalArmed=false;}
 if(held && buttonDownAt && !rescueOpen && now-buttonDownAt>=8000UL){
  tracePhase(TracePhase::RescueOpen);
  rescueOpen=true;
  rescueUntil=now+120000UL;
  WiFi.softAPdisconnect(true);
  wifiApOn=WiFi.softAP("CIELO96-RESCATE");
  apProtected=false;
  record("RESCATE_ABIERTO",wifiApOn?"AP sin clave 120s y API solo lectura":"Fallo al levantar AP");
 }
 if(!held && buttonDownAt){
  const uint32_t heldMs=now-buttonDownAt;
  buttonDownAt=0;
  if(heldMs>=3000UL && heldMs<8000UL && !rescueOpen){
   if(!blePilotAttempted){
    blePilotRequested=true;record("BLE_PILOTO_SOLICITADO","BLE activado manualmente");
   }else if(WiFi.status()==WL_CONNECTED){
    otaPhysicalUntil=now+90000UL;
    record("OTA_VENTANA_FISICA","90 segundos para carga privada desde Bambu; requiere clave");
   }
  }
 }
 if(rescueOpen && (int32_t)(now-rescueUntil)>=0){
  tracePhase(TracePhase::RescueClose);
  WiFi.softAPdisconnect(true);
  wifiApOn=WiFi.softAP("CIELO96-CONFIG",apPassword.c_str());
  apProtected=wifiApOn;rescueOpen=false;
  record("RESCATE_CERRADO","AP privado restaurado despues de 120s");
 }
}
static bool otaNetworkReady(){
 return CIELO_ENABLE_OTA && !rescueOpen && WiFi.status()==WL_CONNECTED;
}
static bool otaBleHealthy(){
 if(!bleReady||cieloWatchdogTripped)return false;
 const auto snap=cielo96::ble_worker_snapshot();
 return snap.heartbeat_age_ms<15000UL &&
        (!snap.in_operation||snap.phase_age_ms<15000UL);
}
static String otaPreflightReason(){
 if(!otaBleHealthy())return "Bluetooth sin respuesta; revisa fase BLE del Informe Maestro";
 if(!currentBootMarkedHealthy){
  if(millis()-bootMs<180000UL)
   return String("Arranque en observacion: faltan ")+String((180000UL-(millis()-bootMs)+999UL)/1000UL)+" segundos";
  return "Arranque sin validacion: consulta el Informe Maestro";
 }
 if(!timeOK()||!cielo96::profileValid(profile))return "Hora o curvas no validas";
 if(labTxEnabled()||lab.scanPending||lab.probePending||queue.busy())
  return "Hay una operacion Bluetooth pendiente";
 if(cieloChReturnPending||cieloChAwaitResponse)return "Retorno de Chihiros pendiente";
 if(pvOffObligation && pvSafety!=PvSafetyState::OffGattOk)
  return "Pez Verde tiene POWER OFF nocturno pendiente; espera GATT o usa su app";
 return "";
}
static void otaPreflight(){
 if(rescueOpen)return fail(403,"Rescate solo lectura");
 const String reason=otaPreflightReason();
 String j="{\"ok\":true,\"ready\":";
 j+=reason.length()?"false":"true";
 j+=",\"reason\":"+jsonQuote(reason);
 j+=",\"ota_paired\":"+String("false");
 j+=",\"boot_observation_remaining_s\":"+String(!currentBootMarkedHealthy && millis()-bootMs<180000UL?(180000UL-(millis()-bootMs)+999UL)/1000UL:0);
 j+=",\"physical_permission\":false,\"physical_required\":false";
 j+=",\"physical_remaining_s\":"+String(0);
 j+=",\"pv_active\":"+String(cieloPvRun?"true":"false");
 j+=",\"ch_active\":"+String(cieloChRun?"true":"false");
 j+=",\"return_pending\":"+String(cieloChReturnPending?"true":"false");
 const auto bleSnap=cielo96::ble_worker_snapshot();
 j+=",\"ble_heartbeat_age_ms\":"+String(bleSnap.heartbeat_age_ms);
 j+=",\"ble_phase\":"+jsonQuote(cielo96::ble_worker_phase_name(bleSnap.phase));
 j+=",\"ble_phase_age_ms\":"+String(bleSnap.phase_age_ms);
 j+=",\"ble_device\":"+String(bleSnap.device);
 j+=",\"ota_boot_recovery\":\"app_rollback_when_setup_runs\"}";
 jsonSend(200,j);
}
static void otaResumePreviousControl(){
 if(!otaBleHealthy()||!timeOK()||!cielo96::profileValid(profile)||
    cieloChReturnPending||cieloChAwaitResponse||customResumePending){
  record("OTA_REANUDACION_MANUAL","No es seguro reanudar: verificar My Chihiros en su app");
  return;
 }
 cieloAlwaysOn=otaTxn.wasAlwaysOn;
 pvControlDesired=otaTxn.wasPv;
 cieloPvRun=otaTxn.wasPv;
 cieloChRun=otaTxn.wasCh;
 if(cieloChRun&&!prefs.putBool("v4_ch_takeover",true)){
  cieloChRun=false;
  record("OTA_REANUDACION_PARCIAL","NVS no disponible: Chihiros requiere My Chihiros");
 }
 if(cieloAlwaysOn) prefs.putBool("v5_always",true);
 lastPvDesired=false;lastChDesired=false;lastScheduleAt=millis()-30000UL;
 record("OTA_CONTROL_REANUDADO","Control previo solicitado (sin confirmacion optica)");
}
static void otaAbortPreparation(const char* reason){
 if(otaTxn.phase==OtaPhase::Uploading||otaTxn.phase==OtaPhase::Completed)return;
 if(otaTxn.phase==OtaPhase::Idle)return;
 otaTxn.phase=OtaPhase::Failed;
 otaTxn.reason=reason;
 record("OTA_PREPARACION_ABORTADA",otaTxn.reason);
 otaResumePreviousControl();
}
static void otaPreparationTick(){
 if(otaTxn.phase!=OtaPhase::Preparing&&otaTxn.phase!=OtaPhase::Ready)return;
 const uint32_t now=millis();
 if(now-otaTxn.started>90000UL){
  otaAbortPreparation("Tiempo de preparacion o permiso fisico agotado");return;
 }
 if(!otaBleHealthy()){
  otaAbortPreparation("Bluetooth dejo de responder; verificar My Chihiros");return;
 }
 if(otaTxn.phase==OtaPhase::Ready)return;
 if(queue.busy()||lab.scanPending||lab.probePending||customResumePending ||
    cieloChAwaitResponse||cieloChReturnPending)return;
 if(cieloChWasDriven){
  if(otaTxn.returnAsked){
   otaAbortPreparation("No se pudo confirmar el retorno GATT de My Chihiros");return;
  }
  otaTxn.returnAsked=true;
  cieloRequestReturn("Actualizacion OTA: ceder Chihiros a My Chihiros");
  otaTxn.reason="Devolviendo el control personalizado a My Chihiros";
  return;
 }
 if(!otaTxn.releaseAsked){
  if(!cielo96::ble_release_request(0))return;
  otaTxn.releaseAsked=true;
  otaTxn.reason="Liberando la conexion de Pez Verde";
  return;
 }
 if(!cielo96::ble_link_status(0).released_to_app)return;
 otaTxn.phase=OtaPhase::Ready;
 otaTxn.reason="Ambas conexiones cedidas; listo para recibir firmware";
 record("OTA_PREPARADA","Worker libre; Chihiros curva personalizada GATT OK, no verificacion optica");
}
static void otaPrepare(){
 if(workLight.active()||workLightPreparing)return fail(409,"Para la luz de mantenimiento antes de preparar la actualizacion");
 if(!CIELO_ENABLE_OTA)return fail(503,"OTA desactivada");
 if(rescueOpen)return fail(403,"Rescate solo lectura");
 if(!requireAdminWrite())return;
 if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready ||
    otaTxn.phase==OtaPhase::Uploading || otaBusy)
  return fail(409,"Ya existe una preparacion o carga OTA");
 if(!otaBleHealthy()||!currentBootMarkedHealthy||!timeOK()||
    !cielo96::profileValid(profile) || !wifiCoexistReady()||
    labTxEnabled()||lab.scanPending||lab.probePending||
    customResumePending||cieloChReturnPending||cieloChAwaitResponse)
  return fail(423,"No es seguro preparar OTA: consulta comprobacion previa");
 otaTxn=OtaTransaction{};
 otaTxn.phase=OtaPhase::Preparing;otaTxn.started=millis();
 otaTxn.wasPv=cieloPvRun;otaTxn.wasCh=cieloChRun;otaTxn.wasAlwaysOn=cieloAlwaysOn;
 otaTxn.reason="Deteniendo nuevas ordenes y vaciando cola Bluetooth";
 isolated315[0].cancel();isolated315[1].cancel();
 cieloPvRun=false;cieloChRun=false;
 queue.cancel_pending(cielo::ble::Device::PezVerde);
 queue.cancel_pending(cielo::ble::Device::Chihiros);
 record("OTA_PREPARACION","Control detenido temporalmente; se conserva perfil Natural V4");
 ok();
}
static void otaPrepareStatus(){
 String j="{\"phase\":";
 const char*phase="idle";
 switch(otaTxn.phase){
  case OtaPhase::Preparing:phase="preparing";break;
  case OtaPhase::Ready:phase="ready";break;
  case OtaPhase::Uploading:phase="uploading";break;
  case OtaPhase::Completed:phase="completed";break;
  case OtaPhase::Failed:phase="failed";break;
  default:break;
 }
 j+=jsonQuote(phase)+",\"reason\":"+jsonQuote(otaTxn.reason);
 j+=",\"age_ms\":"+String(otaTxn.started?millis()-otaTxn.started:0);
 j+=",\"ble_ok\":"+String(otaBleHealthy()?"true":"false");
 j+=",\"return_pending\":"+String(cieloChReturnPending||cieloChAwaitResponse?"true":"false")+"}";
 jsonSend(200,j);
}
static void otaPrepareCancel(){
 if(!requireAdminWrite())return;
 if(otaTxn.phase==OtaPhase::Uploading||otaBusy||otaTxn.phase==OtaPhase::Completed)
  return fail(409,"La instalacion ya esta en curso o completada");
 if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready)
  otaAbortPreparation("Cancelada desde iPhone");
 else if(otaTxn.phase==OtaPhase::Failed)otaResumePreviousControl();
 ok();
}
static bool hashLooksValid(const String& h){
 if(h.length()!=64)return false;
 for(size_t i=0;i<h.length();i++)if(!isxdigit(static_cast<unsigned char>(h[i])))return false;
 return true;
}
static void otaDigestStop(){
 if(otaDigestStarted){mbedtls_sha256_free(&otaDigest);otaDigestStarted=false;}
}
static void startOtaResponse(){
 if(!CIELO_ENABLE_OTA)return fail(503,"OTA local desactivada por seguridad");
 if(!otaAllowed)return fail(403,lastOtaError.c_str());
 if(otaError)return fail(500,lastOtaError.c_str());
 if(!otaSuccess)return fail(500,"La imagen no se ha completado");
 srv.send(200,"text/plain","Firmware recibido y validado por Update; reiniciando");
 delay(400);ESP.restart();
}
static void otaUpload(){
 HTTPUpload&upload=srv.upload();
 if(upload.status==UPLOAD_FILE_START){
  otaAllowed=otaTxn.phase==OtaPhase::Ready && requireAdminWrite() &&
             otaNetworkReady() && currentBootMarkedHealthy &&
             otaBleHealthy() && !labTxEnabled() && !queue.busy() && !otaBusy &&
             !lab.scanPending && !lab.probePending && !customResumePending &&
             !cieloPvRun && !cieloChRun && !cieloChReturnPending && !cieloChAwaitResponse;
  otaSuccess=false;otaError=false;otaBytes=0;otaDigestStop();
  if(!otaAllowed){
   if(otaTxn.phase!=OtaPhase::Ready)lastOtaError="Prepara las pantallas antes de cargar el BIN";
   else if(!otaNetworkReady())lastOtaError="Red Wi-Fi no disponible";
   else if(!currentBootMarkedHealthy)lastOtaError="Arranque aun no verificado";
   else if(!otaBleHealthy())
     lastOtaError="Bluetooth bloqueado: no se puede actualizar de forma segura";
   else if(cieloChReturnPending||cieloChAwaitResponse)
     lastOtaError="Retorno a My Chihiros pendiente: actualizacion detenida";
   else if(cieloPvRun||cieloChRun)
     lastOtaError="Control de luces activo: prepara la actualizacion antes de cargar el BIN";
   else if(queue.busy()||labTxEnabled())
     lastOtaError="Operacion Bluetooth en curso: espera antes de actualizar";
   else lastOtaError="Actualizacion no disponible en este momento";
   otaError=true;record("OTA_RECHAZADA",lastOtaError);return;
  }
  const String expected=srv.header("X-Cielo-Sha256");
  String filename=upload.filename;filename.toLowerCase();
  if(!hashLooksValid(expected) || !filename.endsWith(".bin")){
   lastOtaError="BIN o SHA256 del navegador no valido";otaError=true;return;
  }
  strncpy(otaExpectedSha,expected.c_str(),64);otaExpectedSha[64]='\0';
  const esp_partition_t* target=esp_ota_get_next_update_partition(nullptr);
  if(!target || target->size<1048576 || target->size>0x330000 ||
     !Update.begin(target->size,U_FLASH)){
   lastOtaError="Particion OTA no compatible";otaError=true;return;
  }
  mbedtls_sha256_init(&otaDigest);
  if(mbedtls_sha256_starts_ret(&otaDigest,0)!=0){
   lastOtaError="No se pudo iniciar SHA256";otaError=true;Update.abort();mbedtls_sha256_free(&otaDigest);return;
  }
  otaDigestStarted=true;
  otaBusy=true;otaLastChunkAt=millis();otaTxn.phase=OtaPhase::Uploading;
  otaTxn.reason="Recibiendo firmware y comprobando integridad SHA-256";
  record("OTA_START","BIN local sin clave; comprobacion de compatibilidad e integridad");
 }else if(upload.status==UPLOAD_FILE_WRITE){
  if(!otaAllowed||otaError)return;
  const esp_partition_t* target=esp_ota_get_next_update_partition(nullptr);
  bool written=target && upload.currentSize<=target->size && otaBytes<=target->size-upload.currentSize;
  size_t consumed=0;
  if(written && otaBytes<cielo96::ota::prefixBytes){
   const size_t needed=cielo96::ota::prefixBytes-otaBytes;
   consumed=upload.currentSize<needed?upload.currentSize:needed;
   memcpy(otaPrefix+otaBytes,upload.buf,consumed);
   if(otaBytes+consumed==cielo96::ota::prefixBytes){
    written=cielo96::ota::compatiblePrefix(otaPrefix,sizeof(otaPrefix)) &&
     Update.write(otaPrefix,sizeof(otaPrefix))==sizeof(otaPrefix);
   }
  }
  if(written && consumed<upload.currentSize)
   written=Update.write(upload.buf+consumed,upload.currentSize-consumed)==upload.currentSize-consumed;
  if(!written || mbedtls_sha256_update_ret(&otaDigest,upload.buf,upload.currentSize)!=0){
   lastOtaError="BIN incompatible o escritura OTA interrumpida";otaError=true;Update.abort();otaDigestStop();
  }else {otaBytes+=upload.currentSize;otaLastChunkAt=millis();}
 }else if(upload.status==UPLOAD_FILE_END){
  if(!otaAllowed||otaError){
   otaBusy=false;otaDigestStop();
   if(otaTxn.phase==OtaPhase::Uploading) {
    otaTxn.phase=OtaPhase::Ready;
    otaAbortPreparation(lastOtaError.c_str());
   }
   return;
  }
  if(!otaDigestStarted || mbedtls_sha256_finish_ret(&otaDigest,otaDigestOut)!=0){
   otaError=true;lastOtaError="SHA256 no disponible";Update.abort();otaDigestStop();otaBusy=false;return;
  }
  otaDigestStop();
  static const char hex[]="0123456789abcdef";
  char actual[65];for(unsigned i=0;i<32;i++){actual[i*2]=hex[otaDigestOut[i]>>4];actual[i*2+1]=hex[otaDigestOut[i]&15];}
  actual[64]='\0';
  if(strcasecmp(actual,otaExpectedSha)!=0 || otaBytes<500000){
   otaError=true;lastOtaError="Hash o tamano de firmware no coinciden";Update.abort();
  }else if(prefs.putString("ota_prev",otaRunningPartition)!=otaRunningPartition.length() ||
           prefs.putUChar("ota_attempts",0)!=1){
   lastOtaError="No se pudo guardar el retorno OTA en NVS: instalacion cancelada";
   otaError=true;Update.abort();
  }else if(!Update.end(true)){
   lastOtaError="BIN no validado como firmware ESP32-S3";
   otaError=true;Update.abort();prefs.remove("ota_prev");
  }else{
   otaSuccess=true;otaTxn.phase=OtaPhase::Completed;
   otaTxn.reason="Firmware recibido y verificado por Update; reinicio pendiente";
   lastOtaError="SHA256 coincide, cabecera ESP32-S3/8MB y Update aceptan el BIN";
   otaPhysicalUntil=0;
   record("OTA_OK",String("bytes=")+String(otaBytes)+" validado");
  }
  otaBusy=false;
  if(otaError&&otaTxn.phase==OtaPhase::Uploading){
   otaTxn.phase=OtaPhase::Ready;otaAbortPreparation(lastOtaError.c_str());
  }
 }else if(upload.status==UPLOAD_FILE_ABORTED){
  otaError=true;otaBusy=false;otaAllowed=false;otaSuccess=false;lastOtaError="Carga OTA interrumpida; no se instalo firmware";Update.abort();otaDigestStop();
  if(otaTxn.phase==OtaPhase::Uploading){
   otaTxn.phase=OtaPhase::Ready;otaAbortPreparation("Carga OTA interrumpida");
  }
 }
}
static void applyWifiImage(const cielo96::wificfg::Image& image){
 char ssid[33]{},pass[65]{};
 memcpy(ssid,image.ssid,image.ssidLength);memcpy(pass,image.password,image.passwordLength);
 storedSSID=image.enabled?String(ssid):String("");storedPass=image.enabled?String(pass):String("");
}
static bool wifiChangeAllowed(){
 if(otaBusy||otaTxn.phase!=OtaPhase::Idle){fail(423,"Termina la actualizacion antes de cambiar la Wi-Fi");return false;}
 if(workLight.active()||workLightPreparing){fail(409,"Termina mantenimiento antes de cambiar la Wi-Fi");return false;}
 return true;
}
static void saveWifiConfiguration(bool enabled){
 using namespace cielo96::wificfg;
 if(!wifiChangeAllowed())return;
 const String ssid=enabled?srv.arg("ssid"):String(""),pass=enabled?srv.arg("password"):String("");
 Image desired{},confirmed{};
 if((enabled&&pass.length()<8)||!make(desired,ssid.c_str(),ssid.length(),pass.c_str(),pass.length(),enabled))
  return fail(400,"SSID o clave WPA2 fuera de rango o con caracteres no validos");
 NvsStore store;
 wifiConfigLastSave=save(store,desired,confirmed);store.close();wifiConfigWriteAttempts+=store.writeAttempts;
 if(!wifiConfigLastSave.verified){
  const bool uncertain=wifiConfigLastSave.mayHavePersisted;
  String j="{\"ok\":false,\"error\":"+jsonQuote(uncertain?
   "Guardado Wi-Fi no confirmado. La conexion actual se mantiene en esta sesion; revisa el Informe Maestro antes de reiniciar.":
   "No se pudo guardar la Wi-Fi completa. La conexion actual se mantiene.");
  j+=",\"write_may_have_persisted\":"+String(uncertain?"true":"false")+"}";
  record("WIFI_CONFIG_FALLO",wifiConfigLastSave.stage);
  return jsonSend(wifiConfigLastSave.error==ESP_ERR_NVS_NOT_ENOUGH_SPACE?507:500,j);
 }
 const bool changed=storedSSID!=ssid||storedPass!=pass;
 applyWifiImage(confirmed);
 wifiConfigSelection.origin=Origin::Atomic;wifiConfigSelection.image=confirmed;wifiConfigSelection.active=wifiConfigLastSave.slot;
 wifiConfigSelection.error=0;wifiConfigSelection.degraded=wifiConfigLastSave.degraded;wifiConfigSelection.stage=enabled?"ATOMIC_VERIFIED":"DISABLED_VERIFIED";
 if(wifiConfigLastSave.unchanged)wifiConfigUnchangedSaves++;else wifiConfigVerifiedSaves++;
 record(enabled?"WIFI_CONFIG_GUARDADA":"WIFI_CONFIG_DESACTIVADA",String("generacion=")+String(confirmed.generation));
 // No disconnect or RAM switch before verified persistence; identical requests keep the live link.
 if(changed){lastWiFiAttempt=millis()-31000UL;WiFi.disconnect(false,false);}
 jsonSend(200,String("{\"ok\":true,\"wifi_generation\":")+String(confirmed.generation)+",\"unchanged\":"+String(wifiConfigLastSave.unchanged?"true":"false")+"}");
}
static void configureWifi(){saveWifiConfiguration(true);}
static void disableWifi(){saveWifiConfiguration(false);}
static void loadWifiConfiguration(){
 using namespace cielo96::wificfg;
 NvsStore store;wifiConfigSelection=inspect(store);
 if(wifiConfigSelection.origin==Origin::Atomic){applyWifiImage(wifiConfigSelection.image);record("WIFI_CONFIG_LEIDA",wifiConfigSelection.stage);return;}
 if(wifiConfigSelection.origin==Origin::Blocked){storedSSID="";storedPass="";record("WIFI_CONFIG_BLOQUEADA",wifiConfigSelection.stage);return;}
 // Compatibility reads only. New config writes never split or migrate legacy credentials.
 storedSSID=prefs.getString("ssid",CIELO_WIFI_SSID);storedPass=prefs.getString("wifi_pw",CIELO_WIFI_PASSWORD);
 if(storedSSID.isEmpty()){
  Preferences legacy;
  if(legacy.begin("iwagumi-rgb",true)){
   const String ssid=legacy.getString("homeSsid",""),pass=legacy.getString("homePass","");legacy.end();
   Image checked{};
   if(make(checked,ssid.c_str(),ssid.length(),pass.c_str(),pass.length(),true)){storedSSID=ssid;storedPass=pass;wifiConfigSelection.stage="LEGACY_953_READ_ONLY";}
  }
 }
 if(storedSSID.length()){
  Image checked{};if(!make(checked,storedSSID.c_str(),storedSSID.length(),storedPass.c_str(),storedPass.length(),true)){
   storedSSID="";storedPass="";wifiConfigSelection.origin=Origin::Blocked;wifiConfigSelection.stage="LEGACY_INVALID";
  }
 }
}
static void configureRoutes(){
 srv.on("/api/maintenance",HTTP_GET,[]{if(requirePrivateRead())jsonSend(200,cielo96::maintenanceInventory());});
  // Recursos PWA de solo lectura. No habilitar cache de comandos u OTA offline.
  srv.on("/manifest.webmanifest",HTTP_GET,[]{srv.sendHeader("Cache-Control","no-store");srv.send_P(200,"application/manifest+json",CIELO_MANIFEST);});
  srv.on("/icon.svg",HTTP_GET,[]{srv.sendHeader("Cache-Control","public, max-age=86400");srv.send_P(200,"image/svg+xml",CIELO_ICON_SVG);});
  srv.on("/icon-180.png",HTTP_GET,[]{srv.sendHeader("Cache-Control","public, max-age=86400");srv.send_P(200,"image/png",reinterpret_cast<const char*>(CIELO_ICON_180_PNG),sizeof(CIELO_ICON_180_PNG));});

 const char*keys[]={"Origin","Sec-Fetch-Site","X-Cielo-Sha256"};srv.collectHeaders(keys,sizeof(keys)/sizeof(keys[0]));
 srv.on("/",HTTP_GET,[]{if(!requireLocalRead())return;++httpCount;srv.sendHeader("Cache-Control","no-store");srv.sendHeader("X-Frame-Options","DENY");srv.send_P(200,"text/html; charset=utf-8",CIELO_UI);});
 srv.on("/api/auth/status",HTTP_GET,[]{jsonSend(200,"{\"authenticated\":true,\"mode\":\"LAN_NO_PASSWORD\"}");});
 srv.on("/api/status",HTTP_GET,[]{if(requireLocalRead())statusJson();});
 srv.on("/api/diagnostico/maestro",HTTP_GET,[]{if(!requireLocalRead())return;if(!srv.hasArg("share")&&!requirePrivateRead())return;diagnosticJson();});
 srv.on("/api/service/report",HTTP_GET,[]{if(requireLocalRead()&&(srv.hasArg("share")||requirePrivateRead()))diagnosticJson();});
 srv.on("/api/lab/status",HTTP_GET,[]{if(requirePrivateRead())jsonSend(200,labJson());});
 srv.on("/api/lab/start",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  if(lab.scanPending)return fail(409,"Termina primero el escaneo BLE");
  labStart();ok();
 });
 srv.on("/api/lab/stop",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  lab.running=false;lab.txArmed=false;record("LAB_PARADA","Muestreo y transmision manual detenidos");ok();
 });
 srv.on("/api/lab/scan",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
     otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA bloquea nuevos escaneos BLE");
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  if(!otaBleHealthy())return fail(423,"Bluetooth no responde: no iniciar escaneo");
  if(lab.scanPending||lab.probePending)return fail(409,"Ya hay otra prueba BLE en marcha");
  if(!cielo96::ble_scan_request()){lab.scanRejects++;return fail(503,"Cola de escaneos no disponible");}
  lab.scanRequests++;lab.scanPending=true;lab.scanStartedMs=millis();record("LAB_SCAN_START","Escaneo BLE activo 5s; sin conectar ni escribir GATT");ok();
 });
 srv.on("/api/lab/probe",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
     otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA bloquea sondas BLE");
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  if(!otaBleHealthy())return fail(423,"Bluetooth no responde: no iniciar sonda");
  if(lab.scanPending||lab.probePending||queue.busy()||labTxEnabled())
   return fail(409,"Deten los envios y espera a que terminen las otras operaciones");
  if(srv.arg("confirm")!="SOLO_CONEXION_SIN_ESCRIBIR")return fail(403,"Confirmacion necesaria");
  const String device=srv.arg("device");
  if(device!="chihiros"&&device!="pez_verde")return fail(400,"Dispositivo desconocido");
  uint8_t index=device=="chihiros"?1:0;
  if(!cielo96::ble_probe_request(index)){lab.probeRejected++;return fail(503,"Cola de GATT ocupada");}
  lab.probePending=true;lab.probeStartedMs=millis();lab.probeRequests++;
  record("LAB_GATT_PROBE_INICIO",device+" sin escrituras; desconexion al terminar");ok();
 });
 srv.on("/api/work-light/start",HTTP_POST,[]{if(requireAdminWrite())workLightStart();});
 srv.on("/api/work-light/stop",HTTP_POST,[]{if(requireAdminWrite())workLightStop();});
 srv.on("/api/cielo/v4/status",HTTP_GET,[]{if(requireLocalRead())jsonSend(200,cieloModeJson());});
 srv.on("/api/cielo/v4/start",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
     otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA preparando o instalando");
  if(rescueOpen)return fail(403,"Rescate de solo lectura");
  if(srv.arg("confirm")!="ACTIVAR_NATURAL_V4")return fail(403,"Confirma el control de ambas luces");
  if(!currentBootMarkedHealthy || !bleReady || !timeOK() ||
     !wifiCoexistReady() || !cielo96::profileValid(profile))
   return fail(423,"Espera arranque estable (3 min), BLE, reloj y perfil validos");
  if(queue.busy()||customResumePending||cieloChReturnPending||
     cieloChAwaitResponse||lab.scanPending||lab.probePending||lab.txArmed||
     contrastStage==1||contrastStage==2||contrastStage==4)
   return fail(409,"Existe otra operacion o prueba: termina y repite");
  if(!prefs.putBool("v4_ch_takeover",true))
   return fail(507,"No se pudo proteger el retorno de My Chihiros en NVS");
  if(!prefs.putBool("v5_always",true))
   return fail(507,"No se pudo guardar el control continuo en NVS");
  if(!prefs.putBool("pv_auto",true))
   return fail(507,"No se pudo conservar la recuperacion independiente de Pez Verde");
  workLightCancel("Programacion normal solicitada");
  cieloAlwaysOn=true;cieloResumePending=false;chReconnect.cancel();isolated315[0].cancel();isolated315[1].cancel();
  cieloPvRun=true;cieloChRun=true;cieloWatchdogTripped=false;
  pvControlDesired=true;pvSafety=PvSafetyState::Active;pvRetryNext=0;pvOffNextTry=0;
  cieloPvConsecutiveFailures=0;cieloChConsecutiveFailures=0;
  cieloStartedAt=millis();lastPvDesired=false;lastChDesired=false;
  lastScheduleAt=millis()-30000UL;
  pezManual=false;chiManual=false;
  record("V5_24H_ACTIVADA",String("Curvas activas 24h PV=")+String(profile.pvCount)+" CH="+String(profile.chCount)+"; apagado fisico via POWER OFF");
  ok();
 });
 srv.on("/api/cielo/v4/return",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
     otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA preparando o instalando");
  if(rescueOpen)return fail(403,"Rescate de solo lectura");
  if(srv.arg("confirm")!="VOLVER_MY_CHIHIROS")return fail(403,"Confirma el retorno");
  if(!bleReady)return fail(423,"BLE no disponible: abre My Chihiros directamente");
  if(customResumePending||lab.scanPending||lab.probePending||
     contrastStage==1||contrastStage==2||contrastStage==4)
   return fail(409,"Espera a que finalice el ensayo previo");
  workLightCancel("Retorno a My Chihiros solicitado");
  cieloChRun=false;cieloAlwaysOn=false;cieloResumePending=false;chReconnect.cancel();prefs.putBool("v5_always",false);
  cieloRequestReturn("Emergencia: volver a My Chihiros");
  record("V4_BOTON_MYCHIHIROS","Pez Verde sigue usando Natural V4 si estaba activa");
  ok();
 });
 srv.on("/api/cielo/v4/pause",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(otaTxn.phase==OtaPhase::Preparing||otaTxn.phase==OtaPhase::Ready||
     otaTxn.phase==OtaPhase::Uploading)return fail(423,"OTA ya gestiona las luces: no pulses pausa");
  if(rescueOpen)return fail(403,"Rescate de solo lectura");
  if(srv.arg("confirm")!="PAUSAR_TODO")return fail(403,"Confirma pausa de ambas pantallas");
  workLightCancel("Control pausado por el usuario");
  cieloPvRun=false;cieloChRun=false;cieloAlwaysOn=false;cieloResumePending=false;chReconnect.cancel();prefs.putBool("v5_always",false);
  isolated315[0].cancel();
  pvControlDesired=false;pvOffObligation=false;pvOffInFlightSeq=0;pvSafety=PvSafetyState::Paused;
  if(!prefs.putBool("pv_auto",false))record("PV_NVS_FALLO","Pausa PV no persistida, verificar tras reinicio");
  queue.cancel_pending(cielo::ble::Device::PezVerde);
  if(bleReady)cieloRequestReturn("Pausa total: devolver Chihiros a My Chihiros");
  else {queue.cancel_pending(cielo::ble::Device::Chihiros);record("V4_SIN_BLE","No se puede restaurar Chihiros sin BLE; requiere My Chihiros");}
  record("V4_PAUSA_TOTAL","Pez Verde queda en su ultimo estado; sin nuevos envios de CIELO");
  ok();
 });
 srv.on("/api/chihiros/contrast/start",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(cieloPvRun||cieloChRun)return fail(409,"Pausa Natural V4 antes de ejecutar contrastes");
  if(srv.arg("confirm")!="ENSAYO_30_30_30")return fail(403,"Confirmacion necesaria");
  if(!bleReady||!wifiCoexistReady()||!timeOK())return fail(423,"Bluetooth o reloj sin preparar");
  if(queue.busy()||customResumePending||lab.scanPending||lab.probePending||
     contrastStage==1||contrastStage==4)return fail(409,"Espera a que termine el enlace anterior");
  lab.txArmed=true;lab.txUntil=millis()+LAB_TX_WINDOW_MS;lab.txArmCount++;
  if(!queue.submit(cielo::ble::Device::Chihiros,cielo::ble::Action::Apply,
                   30,30,30,0,millis(),45000)){
   lab.txArmed=false;return fail(503,"No se pudo enviar el contraste 30");
  }
  chiCieloNight=false;chiManual=true;chiManualUntil=millis()+120000UL;
  contrastStage=1;contrastObserved=false;contrastStartedAt=millis();contrastManualAt=0;
  record("CH_CONTRASTE_INICIO","Se solicita 30/30/30 y se espera confirmacion visual del usuario");
  ok();
 });
 srv.on("/api/chihiros/contrast/cancel",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(queue.busy()||contrastStage==1||contrastStage==4)
   return fail(409,"Espera a que termine el envío Bluetooth antes de cancelar");
  lab.txArmed=false;chiManual=false;
  if(contrastStage==1||contrastStage==2)contrastStage=7;
  if(!queue.busy())cielo96::ble_release_request(1);
  record("CH_CONTRASTE_ABORTADO","Ensayo cancelado: recuperar desde My Chihiros si es necesario");
  ok();
 });
 srv.on("/api/chihiros/my-curve-test",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(!bleReady || !labTxEnabled())return fail(423,"Bluetooth no preparado o ensayo sin autorizacion de 90 segundos");
  if(srv.arg("confirm")!="PROBAR_CURVA_MY_CHIHIROS")return fail(403,"Se requiere confirmacion explicita");
  if(contrastStage!=2)return fail(409,"Primero envia 30/30/30 y confirma que la operacion GATT termine");
  if(customResumePending||lab.scanPending||lab.probePending||queue.busy())
   return fail(409,"Bluetooth ocupado: espera a terminar");
  const uint32_t requestId=nextCustomResumeId();
  if(!cielo96::ble_custom_resume_request(requestId))return fail(503,"No se pudo programar ensayo seguro");
  customExpectedRequestId=requestId;
  customResumePending=true;customResumeRequested=millis();
  contrastStage=4;contrastObserved=true;
  chiManual=false;chiAutoPending=false;
  record("CH_CURVA_MYCH_ENSAYO","0x05 [03 FF FF] seleccion curva personalizada; no modifica los puntos; NO probado opticamente");
  ok();
 });
 srv.on("/api/ble/release",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(workLight.active()||workLightPreparing)return fail(409,"Para mantenimiento antes de ceder una pantalla");
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(!bleReady)return fail(423,"Bluetooth aun no inicializado");
  if(queue.busy()||lab.probePending||lab.scanPending)return fail(409,"Espera a que termine la operacion Bluetooth");
  const String device=srv.arg("device");
  if(device!="chihiros"&&device!="pez_verde")return fail(400,"Elige una pantalla valida");
  const uint8_t index=device=="chihiros"?1:0;
  if(device=="chihiros" && cieloChRun)
   return fail(409,"Para volver a My Chihiros utiliza el boton Curvas: Volver a My Chihiros");
  if(!cielo96::ble_release_request(index))return fail(503,"No se pudo solicitar la liberacion");
  record("BLE_CEDER",device+" liberacion solicitada sin ordenes RGB");
  ok();
 });
 srv.on("/api/lab/preview",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(cieloPvRun||cieloChRun)return fail(409,"Pausa Natural V4 antes del modo laboratorio");
  if(!labTxEnabled()||srv.arg("confirm")!="ENSAYO_CURVA")return fail(423,"Autoriza primero el ensayo de curva (90 s)");
  if(!timeOK()||!cielo96::profileValid(profile))return fail(503,"Hora o curva sin validar");
  const String screen=srv.arg("screen");
  const String moment=srv.arg("moment");
  int minute=-1;
  if(moment=="amanecer")minute=900;
  else if(moment=="mediodia")minute=1040;
  else if(moment=="atardecer")minute=1340;
  if(minute<0)return fail(400,"Selecciona amanecer, mediodia o atardecer");
  if(screen=="pez_verde"){
   auto v=cielo::at(profile.pv,profile.pvCount,minute);
   pezManual=true;pezManualUntil=millis()+20000UL;
   submitPv(v,20000);
   record("CURVA_PREVIA_PV",moment+" RGB "+String(v.r)+"/"+String(v.g)+"/"+String(v.b));
  }else if(screen=="chihiros"){
   auto v=cielo::at(profile.ch,profile.chCount,minute);
   chiManual=true;chiManualUntil=millis()+8000UL;
   submitCh(v,8000);
   record("CURVA_PREVIA_CH",moment+" RGB "+String(v.r)+"/"+String(v.g)+"/"+String(v.b));
  }else return fail(400,"Pantalla no valida");
  ok();
 });
 srv.on("/api/lab/tx/arm",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  if(cieloPvRun||cieloChRun)return fail(409,"Primero pausa el modo Natural V4");
  if(srv.arg("confirm")!="HABILITAR_MANUAL")return fail(403,"Confirmacion explicita requerida");
  if(!bleReady||!wifiCoexistReady())return fail(423,"Bluetooth o coexistencia no preparados");
  lab.txArmed=true;lab.txUntil=millis()+LAB_TX_WINDOW_MS;lab.txArmCount++;
  record("LAB_TX_ARMADA","Solo ordenes manuales 90 segundos; scheduler desconectado");ok();
 });
 srv.on("/api/lab/tx/disarm",HTTP_POST,[]{if(!requireAdminWrite())return;
  lab.txArmed=false;record("LAB_TX_DESARMADA","Transmision manual bloqueada");ok();
 });
 srv.on("/api/lab/browser-sample",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate es solo lectura");
  unsigned count=0,avg=0,maximum=0;
  if(!parseBoundedUInt(srv.arg("count"),count,40)||count<1||
     !parseBoundedUInt(srv.arg("avg"),avg,60000)||
     !parseBoundedUInt(srv.arg("max"),maximum,60000))return fail(400,"Muestra de latencia incorrecta");
  lab.browserSamples+=count;lab.browserAvgMs=avg;
  if(maximum>lab.browserMaxMs)lab.browserMaxMs=maximum;
  record("LAB_HTTP","Latencia desde navegador media "+String(avg)+" ms max "+String(maximum)+" ms");ok();
 });
 srv.on("/api/service/status",HTTP_GET,[]{jsonSend(200,String("{\"version\":")+jsonQuote(VERSION)+",\"accessMode\":\"LAN_NO_PASSWORD\",\"otaAuthRequired\":false,\"otaEnabled\":"+String(CIELO_ENABLE_OTA?"true":"false")+",\"otaPaired\":"+String("false")+",\"otaGrantSeconds\":"+String(0)+",\"otaBusy\":"+String(otaBusy?"true":"false")+",\"otaBytes\":"+String(otaBytes)+"}");});
 srv.on("/api/clock",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  const String epochStr=srv.arg("epoch");
  if(epochStr.length()<10 || epochStr.length()>11)return fail(400,"Epoch incorrecto");
  for(size_t i=0;i<epochStr.length();i++)if(epochStr[i]<'0'||epochStr[i]>'9')return fail(400,"Epoch incorrecto");
  const unsigned long long val=strtoull(epochStr.c_str(),nullptr,10);
  if(val<1700000000ULL||val>4102444800ULL)return fail(400,"Epoch fuera de rango");
  struct timeval tv{(time_t)val,0};
  if(settimeofday(&tv,nullptr)!=0)return fail(500,"No se pudo fijar el reloj");
  phoneSyncedThisBoot=true;
  record("HORA_SYNC","Reloj verificado desde telefono; NTP no obligatorio");
  return ok();
 });
  srv.on("/api/curves/commit",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(workLight.active()||workLightPreparing)return fail(409,"Termina mantenimiento antes de guardar curvas");
   if(rescueOpen||otaBusy||otaTxn.phase!=OtaPhase::Idle)return fail(423,"Cambios bloqueados durante rescate o OTA");
   saveBothCurves();
  });
  srv.on("/api/cielo/cadence",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(workLight.active()||workLightPreparing)return fail(409,"Termina mantenimiento antes del ensayo de cadencia");
   if(rescueOpen)return fail(423,"Rescate de solo lectura");cadenceSet();
  });
  srv.on("/api/cielo/cadence",HTTP_GET,[]{if(requirePrivateRead())jsonSend(200,cadenceJson());});
 srv.on("/api/save",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(410,"Ruta antigua retirada: guarda ambas luces con /api/curves/commit");});
 srv.on("/api/reset",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(410,"Ruta antigua retirada: guarda ambas luces con /api/curves/commit");});
 srv.on("/api/chihiros/curve",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(410,"Ruta antigua retirada: guarda ambas luces con /api/curves/commit");});
 srv.on("/api/chihiros/curve/reset",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(410,"Ruta antigua retirada: guarda ambas luces con /api/curves/commit");});
 srv.on("/api/manual",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");manualPv();});
 srv.on("/api/chihiros/manual",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");manualCh();});
 srv.on("/api/chihiros/stop",HTTP_POST,[]{if(!requireAdminWrite())return;
  record("CH_AUTO_INSEGURO","Solicitud rechazado: 0x12 activa escenas y produjo apagado fisico");
  return fail(423,"AUTO Chihiros bloqueado: el modo 0x12 apaga DYSL60; restaura desde My Chihiros");
 });
 srv.on("/api/chihiros/evening/off",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(423,"Programador detenido en R4.4; usa Laboratorio para AUTO manual");});
 srv.on("/api/chihiros/evening/on",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(423,"Programador detenido en R4.4; activacion pendiente de pruebas opticas");});
 srv.on("/api/chihiros/live/stop",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");return fail(423,"Usa Laboratorio con autorizacion para AUTO manual");});
 srv.on("/api/wifi/scan",HTTP_POST,[]{if(!requireAdminWrite())return;
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  if(queue.busy()||otaBusy)return fail(409,"Espera al final de la transmision o actualizacion");
  WiFi.scanDelete();
  const int result=WiFi.scanNetworks(true,false);
  if(result==-2)return fail(503,"No se pudo iniciar la busqueda Wi-Fi");
  record("WIFI_BUSQUEDA","Escaneo asincrono a peticion del usuario, no modifica red actual");
  ok();
 });
 srv.on("/api/wifi/networks",HTTP_GET,[]{if(!requirePrivateRead())return;
  const int count=WiFi.scanComplete();
  String j="{\"pending\":"+String(count==-1?"true":"false")+",\"ssid\":"+jsonQuote(WiFi.SSID());
  j+=",\"ip\":"+jsonQuote(WiFi.status()==WL_CONNECTED?WiFi.localIP().toString():"");
  j+=",\"recovery_ap\":\"CIELO96-CONFIG\",\"recovery_ip\":\"192.168.4.1\",\"networks\":[";
  if(count>0){
   const int limit=count>16?16:count;
   for(int n=0;n<limit;n++){
    if(n)j+=",";
    j+="{\"ssid\":"+jsonQuote(WiFi.SSID(n))+",\"rssi\":"+String(WiFi.RSSI(n))+"}";
   }
  }
  j+="]}";jsonSend(200,j);
 });
 srv.on("/api/wifi",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");configureWifi();});
 srv.on("/api/wifi/forget",HTTP_POST,[]{if(!requireAdminWrite())return;if(rescueOpen)return fail(403,"Rescate solo lectura");disableWifi();});
 srv.on("/api/ota/preflight",HTTP_GET,[]{if(requirePrivateRead())otaPreflight();});
 srv.on("/api/ota/prepare",HTTP_POST,otaPrepare);
 srv.on("/api/ota/prepare/status",HTTP_GET,[]{if(requirePrivateRead())otaPrepareStatus();});
 srv.on("/api/ota/prepare/cancel",HTTP_POST,otaPrepareCancel);
 srv.on("/api/ota/pair",HTTP_POST,[]{if(!requireAdminWrite())return;ok();}); // legacy clients: no key needed
 srv.on("/api/ota/upload",HTTP_POST,[]{
  if(rescueOpen)return fail(403,"Rescate solo lectura");
  startOtaResponse();
 },otaUpload);
 const char*unsupported[]={"/api/chihiros/test","/api/storm/start","/api/storm/stop",
   "/api/chihiros/aurora931/apply","/api/chihiros/aurora931/restore",
   "/api/pez/cielo931/apply","/api/pez/cielo931/restore","/api/pez/cielo94/apply","/api/pez/cielo94/restore",
   "/api/updates/check","/api/updates/install","/api/updates/status",
   "/api/diagnostico/nube/configurar","/api/diagnostico/nube/desactivar","/api/diagnostico/nube/estado","/api/diagnostico/nube/sincronizar"};
 for(const char*path:unsupported){srv.on(path,HTTP_ANY,[]{fail(410,"Funcion antigua retirada; no se ha modificado la iluminacion");});}
 srv.onNotFound([](){fail(404,"Ruta no disponible en CIELO");});
 srv.begin();
}
static void wifiTask(){
 const uint32_t now=millis();
 wl_status_t w=WiFi.status();
 if(lastWifiStatus==WL_CONNECTED && w!=WL_CONNECTED){wifiDisconnects++;record("WIFI_CAIDA","STA desconectada; AP de rescate continua activo");}
 lastWifiStatus=w;
 if(!wifiApOn && now-bootMs>5000){
  wifiApOn=WiFi.softAP("CIELO96-CONFIG",apPassword.c_str());
  apProtected=wifiApOn;
  record("AP_RECUPERACION",String("192.168.4.1; WPA2; disponible=")+String(wifiApOn));
 }
 if(!wifiCoexistReady() && uint32_t(now-lastStatusAt)>15000UL){
  lastStatusAt=now;
  const esp_err_t rc=esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  record(rc==ESP_OK?"COEX_REPARADA":"COEX_ERROR",rc==ESP_OK?"MIN_MODEM activado (AP sin router incluido)":"No se pudo activar MIN_MODEM");
 }
 if(w==WL_CONNECTED){
  wifiRetryDelayMs=30000UL;
  if(!mdnsReady && now-mdnsLastAttempt>30000UL){
   mdnsLastAttempt=now;
   mdnsReady=MDNS.begin("iwagumi-cielo96");
   if(mdnsReady){MDNS.addService("http","tcp",80);record("MDNS_INICIADO","http://iwagumi-cielo96.local");}
   else record("MDNS_PENDIENTE","Se reintentara cuando la red este preparada");
  }
  return;
 }
 if(storedSSID.length() && uint32_t(now-lastWiFiAttempt)>wifiRetryDelayMs &&
    (!bleReady || !queue.busy()) && !otaBusy){
  lastWiFiAttempt=now;
  WiFi.begin(storedSSID.c_str(),storedPass.c_str());wifiFailures++;
  if(wifiRetryDelayMs<120000UL)wifiRetryDelayMs*=2;
 }

}
static void cieloRequestReturn(const char* reason){
 isolated315[1].cancel();
 queue.cancel_pending(cielo::ble::Device::Chihiros);
 lastChDesired=false;chiManual=false;chiCieloNight=false;
 if(cieloChReturnPending||cieloChAwaitResponse)return;
 cieloReturnTries=0;cieloReturnRetryAt=millis();
 cieloChReturnPending=true;cieloReturnReason=reason;
 record("V4_RETORNO_PEDIDO",cieloReturnReason+"; selector personalizado 0x03, no escenas 0x12");
}
// SDK callbacks never send BLE; the main loop performs all safety decisions.
static void bleUnexpectedDisconnectTick(){
 if(!bleReady || rescueOpen || otaBusy || otaTxn.phase!=OtaPhase::Idle)return;
 for(uint8_t device=0;device<2;device++){
  const auto link=cielo96::ble_link_status(device);
  if(link.unexpected_disconnects==observedUnexpectedDisconnect[device])continue;
  observedUnexpectedDisconnect[device]=link.unexpected_disconnects;
  record("BLE_ENLACE_PERDIDO",String(device?"Chihiros":"Pez Verde")+
   " desconexion inesperada; intentar retorno seguro, sin prueba optica");
  workLightCancel("Desconexion Bluetooth: retorno a la programacion");
  // An isolated CH disconnect must not extinguish a healthy daytime PV.
  // Only a PV link loss creates a PV OFF interlock.
  if(device==0 && pvControlDesired && !pvOffObligation){
   pvDisconnectOffSafetyEpisodes++;
   pvDisconnectInterlock=true;
   pvOffObligation=true;pvOffNextTry=millis();pvOffInFlightSeq=0;
   pvSafety=PvSafetyState::OffPending;
   isolated315[0].loss(millis());delivery314[0].invalidate();
   queue.cancel_pending(cielo::ble::Device::PezVerde);lastPvDesired=false;
   record("PV_DESCONEXION_OFF_PENDIENTE","POWER OFF antes de reanudar; sin radio no hay garantia fisica");
  }else if(device==0 && pvControlDesired && pvOffObligation){
   isolated315[0].loss(millis());delivery314[0].invalidate();
   pvOffNextTry=millis();pvSafety=PvSafetyState::OffPending;
   queue.cancel_pending(cielo::ble::Device::PezVerde);
  }
  if(device==1){
   isolatedChDisconnects++;
   record("CH_DESCONEXION_AISLADA","Pez Verde conserva curva y seguridad propias; retorno CH independiente");
  }
  if(device==1 && cieloAlwaysOn && cieloChRun && clockEvidenceTrusted() && cielo96::profileValid(profile) &&
     !cieloChReturnPending && !cieloChAwaitResponse){
   isolated315[1].loss(millis());delivery314[1].invalidate();lastChDesired=false;
   queue.cancel_pending(cielo::ble::Device::Chihiros);++isolatedReturnAvoided315;
   record("CH_RECUPERACION_AISLADA","Mantener control CIELO; nueva consigna despues de espera progresiva");
  }else if(device==1 && cieloChRun && cieloChWasDriven && !cieloChReturnPending && !cieloChAwaitResponse){
   cieloChRun=false;
   if(cieloAlwaysOn)chReconnect.arm(millis());else chReconnect.cancel();
   queue.cancel_pending(cielo::ble::Device::Chihiros);
   cieloRequestReturn("Desconexion BLE inesperada: devolver selector personalizado 0x03 a My Chihiros");
  }
 }
}
static void lightingTask(){
 const uint32_t now=millis();
 if(cieloWatchdogTripped && bleReady && !queue.busy() &&
    cielo96::ble_worker_snapshot().heartbeat_age_ms<3000UL){
  cieloWatchdogTripped=false;pvRetryNext=now;lastPvDesired=false;
  if(pvControlDesired)pvSafety=PvSafetyState::Degraded;
  record("BLE_WORKER_RECUPERADO","Mismo trabajador BLE activo; reintentar seguridad nocturna");
 }
 if(pezManual && (int32_t)(now-pezManualUntil)>=0)pezManual=false;
 if(chiManual && (int32_t)(now-chiManualUntil)>=0)chiManual=false;
 if(!cieloPvRun && !cieloChRun && !cieloChWasDriven && !pvOffObligation && !pvControlDesired){smoothTransition317=false;return;}
 if(bleReady && !cieloWatchdogTripped &&
    cielo96::ble_worker_snapshot().heartbeat_age_ms>45000UL){
  isolated315[0].cancel();isolated315[1].cancel();
  cieloWatchdogTripped=true;cieloPvRun=false;cieloChRun=false;
  if(cieloAlwaysOn)chReconnect.arm(now);
  if(pvControlDesired){pvSafety=PvSafetyState::Degraded;pvRetryNext=now+5000UL;}
  queue.cancel_pending(cielo::ble::Device::PezVerde);
  if(cieloChWasDriven)cieloRequestReturn("Watchdog BLE 45s: parada preventiva y retorno pendiente");
  cieloFallbacks++;
  record("V4_WATCHDOG_PAUSA","BLE no responde: no se garantiza retorno hasta recuperar radio");
  return;
 }
 if(pvControlDesired && timeOK() && cielo96::profileValid(profile)){
  const bool night=cielo96::safety::offRequired(pvControlDesired,timeOK(),cielo96::profileValid(profile),desiredPv().brightness);
  if(night && !pvOffObligation){
   pvDayRecoveryPending=false;
   pvOffObligation=true;pvOffNextTry=now;pvSafety=PvSafetyState::OffPending;
   queue.cancel_pending(cielo::ble::Device::PezVerde);lastPvDesired=false;
   record("PV_OFF_OBLIGATORIO","Consigna cero: POWER OFF prioritario; RGB anterior cancelado");
  }else if(!night && pvOffObligation && !bleRecoveryBootPvSafe && !pvDisconnectInterlock){
   pvOffObligation=false;pvOffNextTry=0;pvOffInFlightSeq=0;pvSafety=PvSafetyState::Active;
   queue.cancel_pending(cielo::ble::Device::PezVerde);lastPvDesired=false;
   record("PV_DIA_REANUDADO","Curva actual recuperada; ningun RGB obsoleto");
  }
 }
  if(cadenceTrial15){
   const auto worker=cielo96::ble_worker_snapshot();
   const bool safe=cielo96::curves::secondsModeSafe(wifiCoexistReady(),
     bleReady&&!cieloWatchdogTripped&&worker.heartbeat_age_ms<15000UL,
     otaTxn.phase==OtaPhase::Idle&&!otaBusy,
     queue.busy()&&worker.phase_age_ms>11000UL,
     heap_caps_get_free_size(MALLOC_CAP_INTERNAL),bleResultErrors-cadenceStartBleErrors);
   if((int32_t)(now-cadenceEndsAt)>=0||!safe){
    cadenceTrial15=false;smoothManual30=true;cadenceFallbacks++;
    cadenceFallbackReason=(int32_t)(now-cadenceEndsAt)>=0?"Ensayo 20 min terminado":"BLE, WiFi, OTA, cola o heap no seguros";
    lastPvDesired=false;lastChDesired=false;
    record("CADENCIA_RETORNO_30S",cadenceFallbackReason);
   }
  }
  const uint32_t cadenceMs=workLight.active()?cielo96::worklight::TickMs:activeCadenceMs();
  const bool pvRetryDue315=isolated315[0].ready(now),chRetryDue315=isolated315[1].ready(now);
  const bool smoothMode=!workLight.active()&&!workLightPreparing&&!otaBusy&&otaTxn.phase==OtaPhase::Idle&&!rescueOpen&&
    !lab.txArmed&&!lab.scanPending&&!lab.probePending&&!pezManual&&!chiManual;
  const bool smoothEval=smoothMode&&(!smoothEvalSeen317||uint32_t(now-smoothEvalAt317)>=cielo96::smooth317::EvalMs);
  if(smoothEval){smoothEvalSeen317=true;smoothEvalAt317=now;}
  // The legacy 30s clock remains for diagnostics, maintenance and exceptional paths.
  if(now-lastScheduleAt<cadenceMs && !pvOffObligation&&!pvRetryDue315&&!chRetryDue315&&!smoothEval)return;
  const bool cadenceDue=now-lastScheduleAt>=cadenceMs;
  if(cadenceDue){lastScheduleAt=now;
    const auto phase=cielo96::ble_worker_snapshot();
    cadenceDiagnostics.sample(queue.busy(),queue.pending(cielo::ble::Device::PezVerde)||queue.pending(cielo::ble::Device::Chihiros),phase.phase_age_ms);
    if(pvOffObligation)cadenceDiagnostics.offPriority++;

    if(workLight.active())workLightTicks++;else if(cadenceTrial15)cadenceTicks15++;else cadenceTicks30++;
    if(queue.busy()||queue.pending(cielo::ble::Device::PezVerde)||queue.pending(cielo::ble::Device::Chihiros))cadenceSkippedBusy++;
  }
 if(!clockEvidenceTrusted() || !cielo96::profileValid(profile)){
  if(cadenceDue)cadenceDiagnostics.invalidClock++;
  if(cieloChWasDriven && !cieloChReturnPending && !cieloChAwaitResponse){
   cieloChRun=false;cieloPvRun=false;cieloFallbacks++;
   cieloRequestReturn("Hora o curva invalida: ceder a My Chihiros");
  }
  if(!bleRecoveryBootPvSafe)return;
 }
 if(!bleReady || !wifiCoexistReady() || rescueOpen){if(smoothEval)smoothGate317.tick(now,false,bleResultErrors,bleSoftTimeouts);if(cadenceDue)cadenceDiagnostics.inhibited++;return;}
 if(cadenceDue)cadenceDiagnostics.evaluated++;
 const bool bleAlive=!cieloWatchdogTripped && (cielo96::ble_worker_snapshot().heartbeat_age_ms<15000UL);
 if(pvOffObligation && pvControlDesired && !otaBusy &&
    otaTxn.phase!=OtaPhase::Preparing && otaTxn.phase!=OtaPhase::Ready &&
    otaTxn.phase!=OtaPhase::Uploading && bleAlive &&
    cielo96::safety::retryDue(now,pvOffNextTry) && !queue.busy() &&
    !customResumePending && !cieloChAwaitResponse){
  queue.cancel_pending(cielo::ble::Device::PezVerde);
  if(queue.submit(cielo::ble::Device::PezVerde,cielo::ble::Action::Apply,0,0,0,0,now,90000UL)){
   pvOffScheduled++;
   pvSafety=pvOffFailures?PvSafetyState::OffRetrying:PvSafetyState::OffPending;
   pvOffNextTry=now+60000UL;
   record("PV_POWER_OFF_ENCOLADO",String("Programado ")+String(pvOffScheduled)+"; envio GATT pendiente");
  }else pvOffNextTry=now+5000UL;
 }
 if(pvControlDesired && !pvOffObligation && !cieloPvRun && bleAlive &&
    cielo96::safety::retryDue(now,pvRetryNext) && otaTxn.phase==OtaPhase::Idle){
  cieloPvRun=true;pvSafety=PvSafetyState::Degraded;lastPvDesired=false;
  record("PV_RECONECTANDO","RGB actual; no reproducir consignas obsoletas");
 }
 const bool chWindow=true; // CIELO controla 24h, incluido RGB 0/0/0
 int normalPick317=-1;
 if(smoothEval){
  const auto snap=cielo96::ble_worker_snapshot();
  const bool safe=currentBootMarkedHealthy&&!otaCandidateBoot&&clockEvidenceTrusted()&&bleReady&&wifiCoexistReady()&&
   !cieloWatchdogTripped&&snap.heartbeat_age_ms<5000UL&&!queue.stalled()&&
   !isolated315[0].waiting&&!isolated315[1].waiting&&!pvDisconnectInterlock&&!customResumePending&&
   !cieloChReturnPending&&!cieloChAwaitResponse&&!chSelectiveHold&&
   heap_caps_get_free_size(MALLOC_CAP_INTERNAL)>=80000UL&&!(healthTrend314.flags&63U)&&
   !stableLatency315[0].warning&&!stableLatency315[1].warning&&!stableLatency315[2].warning;
  const bool fast=smoothGate317.tick(now,safe,bleResultErrors,bleSoftTimeouts)&&!smoothManual30;
  const auto p=desiredPv();const auto c=desiredCh();
  const unsigned pd=cielo96::smooth317::delta(p,prevPv),cd=cielo96::smooth317::delta(c,prevCh);
  const bool pa=cieloPvRun&&!pvOffObligation&&!isolated315[0].waiting;
  const bool ca=cieloChRun&&!chSelectiveHold&&!cieloChReturnPending&&!cieloChAwaitResponse&&!customResumePending&&!isolated315[1].waiting;
  const bool pc=pa&&(!lastPvDesired||pd),cc=ca&&(!lastChDesired||cd);
  const uint32_t sec=secondOfDay(),future=sec<86370?sec+30:86399;
  const bool pt=pa&&(pc||cielo96::smooth317::delta(p,cielo96::smooth317::pv(profile.pv,profile.pvCount,future)));
  const bool ct=ca&&(cc||cielo96::smooth317::delta(c,cielo96::smooth317::ch(profile.ch,profile.chCount,future)));
  smoothTransition317=pt||ct;
  const uint32_t pp=cielo96::smooth317::interval(pd,fast,(pt&&ct)||cadenceTrial15),cp=cielo96::smooth317::interval(cd,fast,(pt&&ct)||cadenceTrial15);
  const bool pdue=pa&&(!lastPvDesired||(pc&&smooth317.due(0,now,pp))||cielo96::presence::refreshDue(now,lastPvDesiredAt));
  const bool cdue=ca&&(!lastChDesired||(cc&&(!(c.r||c.g||c.b)||smooth317.due(1,now,cp)))||cielo96::presence::refreshDue(now,lastChDesiredAt));
  if(!queue.busy()&&!queue.pending(cielo::ble::Device::PezVerde)&&!queue.pending(cielo::ble::Device::Chihiros)){
   // CH zero is urgent; PV day recovery remains the independent legacy priority.
   if(cdue&&cc&&!(c.r||c.g||c.b))normalPick317=1;
   else if(pdue&&pvDayRecoveryPending)normalPick317=0;
   else normalPick317=smooth317.choose(now,pdue,cdue,pc,cc);
  }
 }
 if(cieloPvRun && !pvOffObligation && !pezManual && !lab.txArmed && !queue.pending(cielo::ble::Device::PezVerde) &&
    isolated315[0].permits(now) && (!isolated315[0].waiting||(!otaBusy&&otaTxn.phase==OtaPhase::Idle&&bleAlive)) && ((smoothMode?normalPick317==0:cadenceDue)||pvRetryDue315)){
  const auto v=desiredPv();
  const bool changed=!lastPvDesired||memcmp(&v,&prevPv,sizeof(v))!=0;
  const bool heartbeat=cielo96::presence::refreshDue(now,lastPvDesiredAt); // comprobar BLE aun con RGB estable
  if(changed||heartbeat){
   if(queue.submit(cielo::ble::Device::PezVerde,cielo::ble::Action::Apply,
                   v.r,v.g,v.b,v.brightness,now,90000UL)){
    prevPv=v;lastPvDesired=true;lastPvDesiredAt=now;cieloPvOrders++;smooth317.poll(0,now);
   }
  }
 }
 if(cieloChRun && !chSelectiveHold && chWindow && !chiManual && !lab.txArmed &&
    !cieloChReturnPending && !cieloChAwaitResponse && !customResumePending &&
    !queue.pending(cielo::ble::Device::Chihiros) && isolated315[1].permits(now) &&
    (!isolated315[1].waiting||(!otaBusy&&otaTxn.phase==OtaPhase::Idle&&bleAlive)) &&
    ((smoothMode?normalPick317==1:(cadenceDue||pvOffObligation))||chRetryDue315)){
  const auto v=desiredCh();
  const bool changed=!lastChDesired||memcmp(&v,&prevCh,sizeof(v))!=0;
  const bool heartbeat=cielo96::presence::refreshDue(now,lastChDesiredAt);
  if(changed||heartbeat){
   bool markerReady=cieloChWasDriven||prefs.getBool("v4_ch_takeover",false);
   if(!markerReady)markerReady=prefs.putBool("v4_ch_takeover",true)!=0;
   if(!markerReady){
    cieloChRun=false;cieloFallbacks++;
    cieloRequestReturn("NVS no disponible: controlar desde My Chihiros");
   }else if(queue.submit(cielo::ble::Device::Chihiros,cielo::ble::Action::Apply,
                   v.r,v.g,v.b,0,now,90000UL)){
    prevCh=v;lastChDesired=true;lastChDesiredAt=now;cieloChOrders++;smooth317.poll(1,now);
   }
  }
 } // Sin cambio automatico a My Chihiros por horario.
}
static void bleTick(){
 uint32_t now=millis();cielo96::BleResult res{};
 while(cielo96::ble_result(res)){
  uint8_t device=res.device==1?1:0;
  DevTelemetry& t=devices[device];t.completed++;t.write_calls+=res.write_calls;t.last_ms=res.duration_ms;
  lastBleSpan[device]=res;
  if(cielo96::r314::cold_discovery_slow(res.duration_ms,res.discovery_ms))++bleColdDiscoverySlow[device];
  else if(res.duration_ms>3500UL)++bleWarmSlow[device];
  latencyHistory[device][latencyCount[device]++%32]=res.duration_ms;

  if(res.duration_ms>t.max_ms)t.max_ms=res.duration_ms;
  if(res.duration_ms>3500)t.slow++;
  if(res.success)t.gatt_ok++;else t.errors++;
  const bool softMatched=queue.active_sequence()==res.sequence&&queue.stalled();
   const bool matched=queue.complete(res.sequence,res.success,now);bleResultCount++;
   if(res.action==static_cast<uint8_t>(cielo::ble::Action::Apply)){
    const uint8_t cls=device?2:(res.off_sent?0:1);
    if(!res.success||!matched||res.discovery_ms||res.connect_ms||res.service_ms||res.characteristic_ms){
     if(device)stableLatency315[2].observe(false,0,0,0);
     else for(uint8_t i=0;i<2;++i)stableLatency315[i].observe(false,0,0,0);
    }else stableLatency315[cls].observe(true,res.duration_ms,0,0);
   }
   bleClass314[device].softResult(softMatched&&matched,res.success);
   bleClass314[device].observe(uptimeMillis64(),res.success,res.duration_ms,res.discovery_ms,res.connect_ms);
  const bool urgentOff315=device==0&&pvOffObligation;
  const bool offEvidence315=!urgentOff315||res.off_sent||cielo96::safety::isOffAck(pvOffObligation,pvOffInFlightSeq,res.sequence);
  if(matched&&urgentOff315&&!offEvidence315&&isolated315[device].sequence==res.sequence)
   isolated315[device].invalidate();
  const auto isolatedResult315=isolated315[device].complete(res.sequence,matched,res.success,now,urgentOff315);
  const bool autoResult315=isolatedResult315==cielo96::dev2::Result::Accepted||isolatedResult315==cielo96::dev2::Result::Failed;
  const auto oldAck317=delivery314[device].ack;
  const bool hadAck317=delivery314[device].hasAck;
  if(delivery314[device].finish(res.sequence,matched,res.success&&isolatedResult315!=cielo96::dev2::Result::Stale,uptimeMillis64(),res.off_sent)&&
     (!hadAck317||!cielo96::health314::equivalent(oldAck317,delivery314[device].ack,device==0))){
   const auto next=delivery314[device].ack;
   const uint8_t a[]={oldAck317.r,oldAck317.g,oldAck317.b,oldAck317.brightness},b[]={next.r,next.g,next.b,next.brightness};
   smooth317.ack(device,now);smooth317.trace(clockEvidenceTrusted()?uint32_t(time(nullptr)):0,now,res.duration_ms,device,hadAck317,a,b);
  }
  if(matched&&isolatedResult315==cielo96::dev2::Result::Stale){
   if(device==0&&pvOffInFlightSeq==res.sequence){pvOffInFlightSeq=0;pvOffNextTry=now;}
   queue.cancel_pending(device?cielo::ble::Device::Chihiros:cielo::ble::Device::PezVerde);
   if(device)lastChDesired=false;else lastPvDesired=false;
   record("BLE_RESULTADO_INVALIDADO","Resultado anterior a perdida de enlace o cesion; no confirma recuperacion");
  }
  if(autoResult315&&!res.success){
   delivery314[device].invalidate();
   workLightCancel("Fallo Bluetooth: mantenimiento cancelado");
   queue.cancel_pending(device?cielo::ble::Device::Chihiros:cielo::ble::Device::PezVerde);
   if(device)lastChDesired=false;else lastPvDesired=false;
  }
  if(autoResult315 && res.action==static_cast<uint8_t>(cielo::ble::Action::Apply) &&
     (cieloPvRun||cieloChRun||cieloChWasDriven||pvOffObligation)){
   if(res.device==0 && (cieloPvRun||pvOffObligation)){
    const bool wasOffCommand=pvOffObligation && (res.off_sent||cielo96::safety::isOffAck(pvOffObligation,pvOffInFlightSeq,res.sequence));
    if(wasOffCommand)pvOffInFlightSeq=0;
    if(pvOffObligation && !wasOffCommand){
     record("PV_RESULTADO_ANTERIOR","Un resultado GATT previo no confirma apagado nocturno");
    }else if(res.success){
     cieloPvConfirmed++;cieloPvConsecutiveFailures=0;cieloLastSuccessfulPvAt=now;
     if(wasOffCommand){
      pvOffLastGatt=now;pvOffFailures=0;pvSafety=PvSafetyState::OffGattOk;
      pvOffNextTry=now+300000UL; // Confirmed OFF: five-minute check; failed OFF uses urgent backoff.
      if(pvDisconnectInterlock){
       pvDisconnectInterlock=false;
       record("PV_DESCONEXION_OFF_GATT_OK","OFF de seguridad aceptado; solo se reanuda RGB diurno vigente");
      }
      record("PV_POWER_OFF_GATT_OK","POWER OFF GATT OK; sin verificacion optica");
     }else {
      pvSafety=PvSafetyState::Active;
      if(pvDayRecoveryPending){
       pvDayRecoveryPending=false;pvDayRecoveryGattOk++;
       record("PV_DIA_RECUPERACION_GATT_OK","Consigna actual aceptada por GATT; luminosidad real no verificada");
      }
     }
    }else if(wasOffCommand){
     ++pvOffFailures;++pvOffFailedResults315;
     const uint32_t backoff=cielo96::safety::offRetryDelayMs(pvOffFailures);
     pvOffNextTry=now+backoff;pvSafety=PvSafetyState::OffRetrying;
     record("PV_POWER_OFF_REINTENTO",String("Fallo ")+String(pvOffFailures)+"; nueva orden OFF de seguridad en "+String(backoff/1000UL)+"s");
    }else{
     if(cieloPvConsecutiveFailures<255)++cieloPvConsecutiveFailures;
     pvSafety=PvSafetyState::Degraded;
     record("PV_REINTENTO_AISLADO","Recalcular RGB al vencer espera; OFF nocturno conserva prioridad");
    }
   }
   if(res.device==1 && (cieloChRun||cieloChWasDriven)){
    if(res.success){
     cieloChConfirmed++;cieloChWasDriven=true;cieloChConsecutiveFailures=0;cieloLastSuccessfulChAt=now;
     // A late completion from the previous owner must not cancel the armed retry.
     if(matched&&cieloChRun&&!cieloChReturnPending&&!cieloChAwaitResponse)chReconnect.success();
    }else if(cieloChRun&&cieloAlwaysOn&&clockEvidenceTrusted()&&cielo96::profileValid(profile)){
     if(cieloChConsecutiveFailures<255)++cieloChConsecutiveFailures;
     ++isolatedReturnAvoided315;
     record("CH_REINTENTO_AISLADO","Recalcular RGB tras espera; sin retorno 0x03");
    }else if(++cieloChConsecutiveFailures>=2){
     cieloChRun=false;cieloFallbacks++;
     if(cieloAlwaysOn)chReconnect.arm(now);
     cieloRequestReturn("2 errores BLE de Chihiros sin control autonomo valido");
    }
   }
  }
  if(contrastStage==1 && res.device==1 &&
     res.action==static_cast<uint8_t>(cielo::ble::Action::Apply)){
   contrastStage=res.success?2:3;
   contrastManualAt=now;
   record(res.success?"CH_CONTRASTE_30_GATT_OK":"CH_CONTRASTE_30_GATT_FALLO",
     String("30/30/30: ")+String(res.reason)+" "+String(res.duration_ms)+"ms; cambio visual por verificar");
   if(!res.success)lab.txArmed=false;
  }
  if(res.success && res.device<2 && bootFirstGattMs[res.device]==0)bootFirstGattMs[res.device]=now-bootMs;
   if(res.duration_ms>bleDurationMax)bleDurationMax=res.duration_ms;
  if(res.duration_ms>3500UL){bleSlowCount++;
    const bool cold=cielo96::r314::cold_discovery_slow(res.duration_ms,res.discovery_ms);
    record(cold?"BLE_LENTO_DESCUBRIMIENTO":"BLE_LENTO",String(res.device?"CH ":"PV ")+String(res.duration_ms)+"ms; scan="+String(res.discovery_ms)+"ms");}
  bool autoResult=(res.device==1 && res.action==static_cast<uint8_t>(cielo::ble::Action::RestoreAuto));
  if(!res.success){
   bleResultErrors++;lastBleError=String(res.device?"CH ":"PV ")+String(res.reason);record("BLE_ERROR",lastBleError);
   if(autoResult){chiAutoPending=false;record("CH_AUTO_ERROR","AUTO no restaurado: fallo GATT");}
  }else if(autoResult){
   chiAutoPending=false;record("CH_AUTO","GATT completado, efecto optico no verificado");
  }
 }
 queue.tick(now);
 const uint32_t timeoutNow=queue.metrics().soft_timeouts;
 if(timeoutNow>bleSoftTimeouts){bleSoftTimeouts=timeoutNow;record("BLE_SOFT_TIMEOUT","Operacion supera 3,5s; puede terminar correctamente. No es por si sola un fallo");}
 const bool validBootDay=timeOK() && cielo96::profileValid(profile) && desiredPv().brightness>0;
 const bool pvBootDayWait=cielo96::r314::prioritize_pv_day(now-bootMs,
   bleRecoveryBootPvSafe,pvOffLastGatt!=0,validBootDay,clockEvidenceTrusted());
 const bool pvDayFirst=pvBootDayWait ||
   (pvDayRecoveryPending && cielo96::pvday::defer_ch_return(true,now-pvDayRecoveryStarted));
 const bool pvOffFirst=pvOffObligation && pvSafety!=PvSafetyState::OffGattOk &&
   pvOffFailures<3 && queue.pending(cielo::ble::Device::PezVerde);
 if(cieloChReturnPending && !chSelectiveHold && !pvOffFirst && !pvDayFirst && !queue.busy() && !customResumePending &&
    !lab.scanPending && !lab.probePending &&
    (int32_t)(now-cieloReturnRetryAt)>=0){
   const uint32_t requestId=nextCustomResumeId();
   if(cielo96::ble_custom_resume_request(requestId)){
    customExpectedRequestId=requestId;
    cieloChReturnPending=false;cieloChAwaitResponse=true;
    customResumePending=true;customResumeRequested=now;cieloReturnTries++;
    record("V4_RETORNO_ENVIANDO",String("Intento ")+String(cieloReturnTries)+" modo personalizado 0x03");
   }else{
    cieloReturnRetryAt=now+2500UL;
   }
 }
 // An unsent CH return must not monopolize the shared queue during its backoff.
 if(cieloChAwaitResponse||customResumePending||lab.scanPending||lab.probePending)return;
 if(cieloChReturnPending)queue.cancel_pending(cielo::ble::Device::Chihiros);
 cielo::ble::Command cmd{};
 if(queue.start_next(now,cmd,(pvOffObligation && pvSafety!=PvSafetyState::OffGattOk)||pvDayFirst)){
  const bool schedulerPV=(cieloPvRun||pvOffObligation)&&cmd.device==cielo::ble::Device::PezVerde&&cmd.action==cielo::ble::Action::Apply;
  if(cieloChReturnPending && (pvOffFirst||pvDayFirst) && cmd.device!=cielo::ble::Device::PezVerde){
   queue.complete(cmd.sequence,false,now);
   record("PV_OFF_PRIORIDAD","La orden POWER OFF de Pez Verde precede al retorno My Chihiros");
   return;
  }
  if(schedulerPV && cielo96::safety::forbidStaleRgb(pvOffObligation,cmd.brightness)){
   queue.complete(cmd.sequence,false,now);
   queue.cancel_pending(cielo::ble::Device::PezVerde);
   record("PV_RGB_OBSOLETO_BLOQUEADO","No enviar RGB viejo durante obligacion de apagado");
   return;
  }
  if(schedulerPV && pvOffObligation && cmd.brightness==0){
   pvOffInFlightSeq=cmd.sequence;pvOffAttempts++;pvOffLastTry=now;
   record("PV_POWER_OFF_INTENTO",String("Envio BLE intentado ")+String(pvOffAttempts)+"; resultado pendiente");
  }
  const bool schedulerCH=cieloChRun&&timeOK()&&!cieloChReturnPending&&!cieloChAwaitResponse&&
    cmd.device==cielo::ble::Device::Chihiros&&cmd.action==cielo::ble::Action::Apply;
  const uint8_t d=cmd.device==cielo::ble::Device::Chihiros?1:0;
  const bool autoApply315=(schedulerPV&&(pvOffObligation||(!pezManual&&!labTxEnabled())))||
    (schedulerCH&&!chiManual&&!labTxEnabled());
  // A recovery command may have waited behind another radio operation. Refresh
  // the payload at dispatch; never replay a cached target across a curve boundary.
  if(autoApply315&&!isolated315[d].waiting&&!(d==0&&pvOffObligation)&&!workLight.active()){
   if(!clockEvidenceTrusted()||!cielo96::profileValid(profile)||otaBusy||otaTxn.phase!=OtaPhase::Idle){
    queue.complete(cmd.sequence,false,now);queue.cancel_pending(cmd.device);
    if(d)lastChDesired=false;else lastPvDesired=false;return;
   }
   if(d){const auto v=desiredCh();cmd.r=v.r;cmd.g=v.g;cmd.b=v.b;prevCh=v;lastChDesiredAt=now;}
   else {const auto v=desiredPv();cmd.r=v.r;cmd.g=v.g;cmd.b=v.b;cmd.brightness=v.brightness;prevPv=v;lastPvDesiredAt=now;}
  }
  if(autoApply315&&isolated315[d].waiting&&!(d==0&&pvOffObligation)){
   if(!clockEvidenceTrusted()||!cielo96::profileValid(profile)||otaBusy||otaTxn.phase!=OtaPhase::Idle||
      !isolated315[d].permits(now)){
    queue.complete(cmd.sequence,false,now);queue.cancel_pending(cmd.device);
    if(d)lastChDesired=false;else lastPvDesired=false;
    return;
   }
   if(d){const auto v=desiredCh();cmd.r=v.r;cmd.g=v.g;cmd.b=v.b;prevCh=v;lastChDesiredAt=now;}
   else {const auto v=desiredPv();cmd.r=v.r;cmd.g=v.g;cmd.b=v.b;cmd.brightness=v.brightness;prevPv=v;lastPvDesiredAt=now;}
  }
  if(chSelectiveHold && cmd.device==cielo::ble::Device::Chihiros){
    queue.complete(cmd.sequence,false,now);
    queue.cancel_pending(cielo::ble::Device::Chihiros);lastChDesired=false;
    record("CH_AISLAMIENTO_TX","Orden Chihiros no enviada: limpieza SDK pendiente");
  }else if(!labTxEnabled()&&!schedulerPV&&!schedulerCH){
    if(cmd.device==cielo::ble::Device::Chihiros && cmd.action==cielo::ble::Action::RestoreAuto){
     chiAutoPending=false;record("CH_AUTO_NO_ENVIADO","AUTO bloqueado; accion fisica pendiente");
    }
    queue.complete(cmd.sequence,false,now);
    lab.txBlocked++;record("LAB_TX_BLOQUEADA","Cola BLE abortada: autorizacion caducada");
  }else if(!cielo96::ble_dispatch(cmd)){
    queue.complete(cmd.sequence,false,now);
    if(autoApply315){
     queue.cancel_pending(cmd.device);
     isolated315[d].rejected(now,d==0&&pvOffObligation);delivery314[d].invalidate();
     if(d)lastChDesired=false;else lastPvDesired=false;
     workLightCancel("Cola Bluetooth rechazada: retorno a la programacion");
    }
    if(pvOffObligation && pvOffInFlightSeq==cmd.sequence){
     pvOffInFlightSeq=0;pvOffFailures++;pvOffQueueRejects315++;
     pvOffNextTry=now+cielo96::safety::offRetryDelayMs(pvOffFailures);
     pvSafety=PvSafetyState::OffRetrying;
     record("PV_POWER_OFF_REINTENTO","Cola BLE rechazada: apagado sigue pendiente");
    }
    record("BLE_COLA_LLENA","No se envio comando al worker");
  }else if(cmd.action==cielo::ble::Action::Apply){
   if(autoApply315){isolated315[d].dispatch(cmd.sequence);smooth317.poll(d,now);}
   uint32_t queuedMs=0;const bool queueKnown=queue.active_age_ms(cmd.sequence,now,queuedMs);
   delivery314[d].dispatch(cmd.sequence,{cmd.r,cmd.g,cmd.b,cmd.brightness},uptimeMillis64(),profileControl314(d),queueKnown,queuedMs);
  }
 }
}
static void chReconnectTick(){
 if(!cieloAlwaysOn){chReconnect.cancel();return;}
 const bool allowed=bleReady && !rescueOpen && !bleRecoveryBootPvSafe &&
  currentBootMarkedHealthy && timeOK() && cielo96::profileValid(profile) &&
  otaBleHealthy() && !otaBusy && otaTxn.phase==OtaPhase::Idle &&
  !labTxEnabled() && !lab.scanPending && !lab.probePending &&
  !chSelectiveHold && !customResumePending && !cieloChReturnPending && !cieloChAwaitResponse &&
  !queue.busy() && !queue.pending(cielo::ble::Device::Chihiros);
 if(!chReconnect.ready(millis(),allowed))return;
 if(!prefs.getBool("v4_ch_takeover",false)&&prefs.putBool("v4_ch_takeover",true)!=1){chReconnect.defer(millis());return;}
 chReconnect.begin();cieloChRun=true;cieloChConsecutiveFailures=0;
 lastChDesired=false;lastScheduleAt=millis()-30000UL;
 record("CH_RECONEXION_AUTO","Recuperar consigna actual; sin reproducir colores anteriores");
}
static void bleRecoveryTick(){
 const auto snapshot=cielo96::ble_recovery_snapshot();
 const auto actual=cielo96::ble_blockage_snapshot();
 const bool inhibited=otaBusy || rescueOpen || otaTxn.phase==OtaPhase::Preparing ||
  otaTxn.phase==OtaPhase::Ready || otaTxn.phase==OtaPhase::Uploading || otaTxn.phase==OtaPhase::Completed;
 const bool selective=cielo96::selective::hold_ch_only({
  bleReady,actual.pending_ch_age_ms>0,actual.pending_pv_age_ms>0,
  actual.pending_ch_age_ms,actual.worker.heartbeat_age_ms,
  actual.worker.phase_age_ms,actual.worker.device,
  pvOffObligation,inhibited});
 if(selective!=chSelectiveHold){
  chSelectiveHold=selective;
  if(selective){
   ++chSelectiveEpisodes;
   queue.cancel_pending(cielo::ble::Device::Chihiros);
   record("CH_AISLAMIENTO_INICIO","SDK Chihiros pendiente; worker vivo; PV sigue independiente; sin liberar cliente inseguro");
  }else{
   lastChDesired=false;
   record("CH_AISLAMIENTO_FIN","Se reevalua Chihiros; si sigue pendiente o vence plazo, rescate global sigue disponible");
  }
 }
 // Isolated CH cleanup does not imply a dead worker.
 // PV safety and 300 s global fallback are unchanged.
 const uint32_t hbAge=selective?actual.worker.heartbeat_age_ms:snapshot.heartbeat_age_ms;
 const uint32_t phaseAge=selective?actual.worker.phase_age_ms:snapshot.phase_age_ms;
 const auto decision=bleSupervisor.tick(millis(),bleReady,hbAge,
  phaseAge,inhibited,bleRecoveryRtc);
 if(decision==cielo96::recovery::Decision::Exhausted){
  if(!bleRecoveryExhausted)record("BLE_RESCATE_AGOTADO","2 reinicios sin 30min estables: acceso web conservado; revisar luces");
  bleRecoveryExhausted=true;return;
 }
 if(snapshot.heartbeat_age_ms<15000UL)bleRecoveryExhausted=false;
 if(decision!=cielo96::recovery::Decision::Restart)return;
 // No vTaskDelete, BLEDevice::deinit ni reset de colas con una llamada pendiente.
 // Reiniciar el MCU entero elimina conjuntamente tareas, callbacks y radio.
 cielo96::recovery::armRestart(bleRecoveryRtc,snapshot.phase,snapshot.device,snapshot.phase_age_ms);
 bleRecoveryRtc.epoch=timeOK()?uint32_t(time(nullptr)):0;
 bleRecoveryRtc.originBoot=previousBootCount+1;cielo96::recovery::seal(bleRecoveryRtc);
 const auto diagnosticSnapshot=cielo96::ble_blockage_snapshot();
 const auto diagnosis=cielo96::blockage::classify({
  diagnosticSnapshot.worker.phase,diagnosticSnapshot.worker.device,
  diagnosticSnapshot.worker.heartbeat_age_ms,diagnosticSnapshot.worker.phase_age_ms,
  diagnosticSnapshot.pending_pv_age_ms,diagnosticSnapshot.pending_ch_age_ms});
 record("BLE_REINICIO_DIAGNOSTICO",String(cielo96::blockage::name(diagnosis.primary))+
  ", sdk_pending="+String(diagnosis.sdk_pending?"si":"no")+
  ", pending_device="+String(diagnosis.pending_device)+
  ", pending_age_ms="+String(diagnosis.pending_age_ms)+
  ", worker_heartbeat_ms="+String(diagnosticSnapshot.worker.heartbeat_age_ms)+
  ", worker_phase="+String(cielo96::ble_worker_phase_name(diagnosticSnapshot.worker.phase)));
 record("BLE_REINICIO_CONTROL",String("Fase ")+cielo96::ble_worker_phase_name(snapshot.phase)+
  ", dispositivo "+String(snapshot.device)+", bloqueo "+String(snapshot.phase_age_ms)+"ms");
 // RTC conserva la evidencia aunque la cuota del journal NVS impida escribir ahora.
 saveBleRtcPhaseTrace(previousBootCount+1);
 delay(50);ESP.restart();
}
void setup(){
 bootMonotonicUs=uint64_t(esp_timer_get_time());bootMs=millis();Serial.begin(115200);delay(100);
 if(esp_reset_reason()!=ESP_RST_SW || !cielo96::recovery::valid(bleRecoveryRtc)){
  bleRecoveryRtc=cielo96::recovery::Retained{};cielo96::recovery::seal(bleRecoveryRtc);
 }
 bleRecoveryBoot=bleRecoveryRtc.pending==1;
 priorBleRtcTraceValid=bleRecoveryBoot && bleRtcPhaseTrace.magic==CIELO_BLE_RTC_TRACE_MAGIC &&
  bleRtcPhaseTrace.count<=16 && bleRtcPhaseTrace.check==bleRtcPhaseChecksum(bleRtcPhaseTrace);
 bleRecoveryRtc.pending=0;cielo96::recovery::seal(bleRecoveryRtc);
 uint32_t previousPhaseCode=rtcTrace.phase;
 lastResetTraceValid=(rtcTrace.magic==RTC_TRACE_MAGIC &&
  rtcTrace.check==(RTC_TRACE_MAGIC ^ RTC_TRACE_SALT ^ previousPhaseCode));
 if(lastResetTraceValid)lastResetTracePhase=previousPhaseCode;
 tracePhase(TracePhase::Setup);
 Serial.printf("IWAGUMI CIELO %s | ATOMS3-Lite | build experimental\n",VERSION);
 tracePhase(TracePhase::Nvs);
 prefs.begin("cielo96",false);
 previousBootCount=prefs.getUInt("boots",0);
 if(prefs.getBytesLength("restart_v2")==sizeof(restartJournal)){
  prefs.getBytes("restart_v2",&restartJournal,sizeof(restartJournal));
  if(!cielo96::restarts::valid(restartJournal))restartJournal=cielo96::restarts::Journal{};
 }
 cielo96::restarts::Entry entry{};entry.boot=previousBootCount+1;entry.previous=previousBootCount;
 entry.reset=uint8_t(esp_reset_reason());entry.device=255;
 if(bleRecoveryBoot){entry.bleRecovery=true;entry.phase=bleRecoveryRtc.phase;
  entry.device=bleRecoveryRtc.device;entry.stallMs=bleRecoveryRtc.age_ms;entry.stallEpoch=bleRecoveryRtc.epoch;}
 cielo96::restarts::append(restartJournal,entry);
 restartJournalDirty=true;
 // At boot the filesystem is not mounted: defer until the actual reserve is known.
 restartWriteStatus315="DEFERRED_UNTIL_STORAGE_READY";
 restartJournalSavedAt=millis();
 restartJournalWriteFailed315=false; // No API failure yet; first guarded attempt after normal interval.
 priorEvent=prefs.getString("fault_type","ninguno");
 priorEventDetail=prefs.getString("fault_text","ninguno");
 savedFailures=prefs.getUInt("fault_count",0);
 priorBootClean=prefs.getBool("clean",false);
 if(prefs.getBytesLength("boot_hist")==sizeof(bootHistory)){
  prefs.getBytes("boot_hist",bootHistory,sizeof(bootHistory));
  for(const auto &e:bootHistory)if(e.id)bootHistoryCount++;
  if(bootHistoryCount>8)bootHistoryCount=8;
  uint32_t newest=0;uint8_t newestIndex=7;
  for(uint8_t i=0;i<8;i++)if(bootHistory[i].id>=newest){newest=bootHistory[i].id;newestIndex=i;}
  bootHistoryHead=(newestIndex+1)%8;
 }
 bootHistory[bootHistoryHead]={previousBootCount+1,(uint8_t)esp_reset_reason(),(uint8_t)priorBootClean,0};
 bootHistoryHead=(bootHistoryHead+1)%8;if(bootHistoryCount<8)bootHistoryCount++;
 // boot_hist is redundant to restart_v2; preserve NVS headroom for curves.
 if(!nvsPreserveCurveHeadroom()&&nvsOptionalHeadroom(16))prefs.putBytes("boot_hist",bootHistory,sizeof(bootHistory));
 else diagWritesSkippedForSpace++;
 if(prefs.getBytesLength("diag_journal")==sizeof(journal)){
  prefs.getBytes("diag_journal",&journal,sizeof(journal));
  if(journal.magic!=JOURNAL_MAGIC||journal.count>8||journal.head>=8)journal=JournalStore{JOURNAL_MAGIC,0,0,0,{}};
  else {acceptedJournal314=journal;acceptedJournalKnown314=true;}
 }

 prefs.putUInt("boots",previousBootCount+1);
 prefs.putBool("clean",false);
 const esp_partition_t *running=esp_ota_get_running_partition();
 const String previousOtaApp=prefs.getString("ota_prev","");
 otaCandidateBoot=running && (previousOtaApp=="app0"||previousOtaApp=="app1") &&
    previousOtaApp!=String(running->label);
 otaCandidateNeedsGATT=otaCandidateBoot && cielo96::autonomy::enabled(prefs.isKey("v5_always"),prefs.getBool("v5_always",false));
 if(otaCandidateBoot){
  const uint8_t attempts=prefs.getUChar("ota_attempts",0)+1;
  prefs.putUChar("ota_attempts",attempts);
  Serial.printf("CIELO OTA candidato: intento de arranque %u; version %s\n",attempts,VERSION);
  if(attempts>=3){
   const esp_partition_subtype_t back=previousOtaApp=="app0"?
    ESP_PARTITION_SUBTYPE_APP_OTA_0:ESP_PARTITION_SUBTYPE_APP_OTA_1;
   const esp_partition_t *safe=esp_partition_find_first(ESP_PARTITION_TYPE_APP,back,nullptr);
   if(safe && esp_ota_set_boot_partition(safe)==ESP_OK){
    Serial.printf("CIELO OTA: 3 arranques sin validar; volver a %s\n",previousOtaApp.c_str());
    delay(150);ESP.restart();
   }
  }
 }
 const esp_partition_t *next=esp_ota_get_next_update_partition(nullptr);
 otaRunningPartition=running?running->label:"desconocida";
 otaNextPartition=next?next->label:"NO_DISPONIBLE";
 tracePhase(TracePhase::Profile);
 if(curveFs.begin())record("CURVE_FS_OK",curveFs.status());
 else record("CURVE_FS_INACTIVO",curveFs.status());
 if(curveFs.isLittlefs()||!curveFs.ready()){littlefsReadonly.run();record("LITTLEFS_LECTURA",littlefsReadonly.status);}
 knownProfileGeneration=prefs.getUInt("lfs_gen",0);
 loadProfile();
 if(curveFs.isLittlefs()&&curveFs.ready())historyStore315.load(dailyHistory314);
 else historyStore315.status="RAM_ONLY_BACKEND_UNAVAILABLE";
 cieloAlwaysOn=cielo96::autonomy::enabled(prefs.isKey("v5_always"),prefs.getBool("v5_always",false));
 if(cieloAlwaysOn && !prefs.isKey("v5_always") && prefs.putBool("v5_always",true)!=1){
  cieloAlwaysOn=false;record("AUTO_NVS_FALLO","No se pudo guardar el arranque automatico");
 }
 pvControlDesired=prefs.getBool("pv_auto",cieloAlwaysOn);
 if(pvControlDesired && !prefs.isKey("pv_auto") && prefs.putBool("pv_auto",true)!=1){
  pvControlDesired=false;cieloAlwaysOn=false;record("AUTO_NVS_FALLO","No se pudo guardar control PV");
 }
 cieloResumePending=cieloAlwaysOn;
 if(bleRecoveryBoot){
  record("BLE_RESCATE_ARRANQUE",String("Reinicio automatico ")+String(bleRecoveryRtc.attempts)+"; sin confirmacion optica");
  if(pvControlDesired){
   bleRecoveryBootPvSafe=true;pvOffObligation=true;pvOffNextTry=millis();pvSafety=PvSafetyState::OffPending;
  }
 }
 if(pvControlDesired){
  bleRecoveryBootPvSafe=true;pvOffObligation=true;pvOffNextTry=millis();pvSafety=PvSafetyState::OffPending;
 }
 bootTakeover315=prefs.getBool("v4_ch_takeover",false);
 if(bootTakeover315){
  cieloChWasDriven=true;cieloChReturnPending=true;
  cieloReturnRetryAt=millis()+30000UL;
  cieloReturnReason="Recuperacion preventiva tras reinicio del ATOM";
  record("V4_RECUPERACION_BOOT",cieloReturnReason);
 }
 loadWifiConfiguration();
 apPassword=prefs.getString("ap_secret","");
 if(apPassword.length()<12){
   static const char alphabet[]="ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
   apPassword="";
   for(int i=0;i<14;i++)apPassword+=alphabet[esp_random()%(sizeof(alphabet)-1)];
   prefs.putString("ap_secret",apPassword);
 }
 pinMode(ATOMS3_BUTTON_GPIO,INPUT_PULLUP);
 statusPixel.begin();statusPixel.setBrightness(32);statusPixel.clear();statusPixel.show();
 tracePhase(TracePhase::WifiInit);
 WiFi.persistent(false); // The verified application record is the only credentials writer.
 wifiRamStorageVerified=WiFi.mode(WIFI_AP_STA);
 WiFi.setAutoReconnect(false);
 WiFi.setHostname("iwagumi-cielo96");
 wifiApOn=WiFi.softAP("CIELO96-CONFIG",apPassword.c_str());
 apProtected=wifiApOn;
 if(storedSSID.length()){WiFi.begin(storedSSID.c_str(),storedPass.c_str());lastWiFiAttempt=millis();}
 if(!wifiCoexistReady()){
  esp_err_t coex=esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  if(coex!=ESP_OK)record("COEX_PENDIENTE","Se verificara de nuevo al conectar STA");
 }
 tracePhase(TracePhase::Clock);
 sntp_set_time_sync_notification_cb(cieloNtpSynced);
 configTzTime(CIELO_TZ,"pool.ntp.org","time.google.com");
 // RTC witness survives only software resets; never trust time after power loss.
 const uint32_t retainedEpoch=rtcClockWitness.epoch;
 const bool clockWitnessValid=rtcClockWitness.magic==RTC_CLOCK_MAGIC &&
   rtcClockWitness.check==(RTC_CLOCK_MAGIC^retainedEpoch^0x93A714C3UL);
 rtcClockContinuityTrusted=cielo96::r314::trusted_rtc_continuity(
   esp_reset_reason()==ESP_RST_SW,retainedEpoch,uint32_t(time(nullptr)),clockWitnessValid);
 if(rtcClockContinuityTrusted)record("HORA_RTC_CONTINUA","Reinicio software: RTC reciente comprobado; sin escrituras flash");
 bleReady=false; // Do not start BLE until explicit physical authorization.
 record("INICIO",String("reset=")+String((unsigned)esp_reset_reason())+" ("+resetReasonName(esp_reset_reason())+") BLE="+String(bleReady));
 if(abnormalReset(esp_reset_reason()))record("REINICIO_ANOMALO",resetReasonName(esp_reset_reason()));
 Serial.printf("WIFI de rescate si fuera necesaria: CIELO96-CONFIG | clave: %s\n",apPassword.c_str());
 tracePhase(TracePhase::WebInit);
 configureRoutes();
 Serial.printf("CIELO LAN: HTTP sin clave; loop=%u bytes, minimo libre=%u bytes; heap=%u, mayor=%u\n",
  (unsigned)CIELO_LOOP_STACK_BYTES,(unsigned)uxTaskGetStackHighWaterMark(nullptr),
  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
 record("LAN_INICIADA","HTTP local sin contrasena; HTTPS no iniciado para reservar RAM a BLE");
 record("WEB_PRIMERO","HTTP y AP de recuperación inicializados; Bluetooth en espera");
 tracePhase(TracePhase::Idle);
}
void loop(){
 if(!currentBootMarkedHealthy && millis()-bootMs>=180000UL){
  const bool baseHealthy=!otaCandidateBoot ||
   (wifiApOn && wifiCoexistReady() &&
    otaBleHealthy() && clockEvidenceTrusted() && cielo96::profileValid(profile) &&
    !cieloWatchdogTripped && !cieloChReturnPending &&
    !cieloChAwaitResponse && !customResumePending);
  if(baseHealthy){
   currentBootMarkedHealthy=true;
    if(!bootBaseHealthyMs)bootBaseHealthyMs=millis()-bootMs;
   prefs.putBool("clean",true);
   record("ARRANQUE_BASE_VALIDADO",otaCandidateBoot?
     "OTA: HTTP, WiFi, reloj, perfil y BLE listos; pendiente verificacion de GATT":
     "Arranque estable 180 segundos");
  }
 }
 if(otaCandidateBoot && currentBootMarkedHealthy){
  const bool gattReady=(!otaCandidateNeedsGATT ||
   (cieloPvConfirmed>0 && cieloChConfirmed>0)) &&
   wifiApOn && wifiCoexistReady() && otaBleHealthy() &&
   clockEvidenceTrusted() && cielo96::profileValid(profile) && !cieloWatchdogTripped &&
   !cieloChReturnPending && !cieloChAwaitResponse && !customResumePending && !otaBusy;
  if(otaHealthyWindow.tick(millis(),gattReady)){
   if(prefs.putUChar("ota_attempts",0)==1 && prefs.remove("ota_prev")){
    otaCandidateBoot=false;
    record("OTA_POSTARRANQUE_OK","WiFi+reloj+BLE+perfil y GATT cuando procede; optica no medida");
   }
  }
 }
 if(otaCandidateBoot && millis()-bootMs>=600000UL){
  const String back=prefs.getString("ota_prev","");
  const esp_partition_subtype_t subtype=back=="app0"?
   ESP_PARTITION_SUBTYPE_APP_OTA_0:ESP_PARTITION_SUBTYPE_APP_OTA_1;
  const esp_partition_t*safe=(back=="app0"||back=="app1")?
   esp_partition_find_first(ESP_PARTITION_TYPE_APP,subtype,nullptr):nullptr;
  if(safe && esp_ota_set_boot_partition(safe)==ESP_OK){
   record("OTA_ROLLBACK","Sin salud completa tras 10min; regreso a particion anterior");
   delay(150);ESP.restart();
  }else{
   record("OTA_ROLLBACK_IMPOSIBLE","Recuperar manualmente por USB");
   otaCandidateBoot=false;
  }
 }
 if(otaBusy && millis()-otaLastChunkAt>120000UL){
  Update.abort();otaBusy=false;otaAllowed=false;otaError=true;
  lastOtaError="OTA detenida por falta de datos durante 120 segundos";
  otaDigestStop();
  if(otaTxn.phase==OtaPhase::Uploading){
   otaTxn.phase=OtaPhase::Ready;otaAbortPreparation(lastOtaError.c_str());
  }
 }
 tracePhase(TracePhase::Http);srv.handleClient();
 tracePhase(TracePhase::Button);physicalButtonTask();
 tracePhase(TracePhase::WifiTick);wifiTask();
 if(!blePilotRequested && !bleReady &&
    cielo96::r314::may_start_ble(millis()-bootMs,wifiApOn,wifiCoexistReady(),rescueOpen,
      blePilotAttempted,(int32_t)(millis()-bleInitRetryAt)>=0)){
  blePilotRequested=true;
  record("BLE_AUTO_SOLICITADO","AP privado listo, 30s desde arranque; router domestico no requerido");
 }
 if(blePilotRequested && !blePilotAttempted && !rescueOpen){
  tracePhase(TracePhase::Ble);
  blePilotRequested=false;
  if(!wifiCoexistReady())WiFi.setSleep(true);
  if(!wifiCoexistReady()){
   record("BLE_COEX_BLOQUEADO","WiFi modem sleep obligatorio en ESP-IDF 4.4; sin iniciar BLE");
  }else{
   blePilotAttempted=true;
   record("BLE_COEX_VALIDADO",wifiSleepName());
   record("BLE_PILOTO_INICIO","Se prueba Bluetooth con HTTP ya activo");
   bleReady=cielo96::ble_begin();
   if(bleReady && !bootBleStartMs)bootBleStartMs=millis()-bootMs;
   if(!bleReady){++bleInitFailures;bleInitRetryAt=millis()+30000UL;
     if(bleInitFailures<3)blePilotAttempted=false;}
   record(bleReady?"BLE_PILOTO_PREPARADO":"BLE_PILOTO_ERROR",bleReady?"Tarea BLE creada":"No se pudo crear tarea BLE; reintento limitado");
  }
 }
 workLightTick();
 // The worker checks this atomic interlock again after connecting and before each PV frame.
 cielo96::ble_set_pv_off_required(pvOffObligation);
 cielo96::ble_keep_links(!otaBusy&&otaTxn.phase==OtaPhase::Idle&&!rescueOpen&&pvControlDesired,
  !otaBusy&&otaTxn.phase==OtaPhase::Idle&&!rescueOpen&&cieloChRun&&!cieloChReturnPending);
 // Tras un rescate, encolar OFF antes que el retorno Chihiros, incluso sin hora.
 if(bleRecoveryBootPvSafe)lightingTask();
 if(bleReady && !rescueOpen){
  tracePhase(TracePhase::Ble);
  // Consume link-loss callbacks before accepting results or starting another command.
  bleUnexpectedDisconnectTick();cielo96::ble_set_pv_off_required(pvOffObligation);
  bleTick();bleUnexpectedDisconnectTick();
  cielo96::ble_set_pv_off_required(pvOffObligation);
 }
 if(bleRecoveryBootPvSafe && pvOffLastGatt && currentBootMarkedHealthy && timeOK() &&
    cielo96::profileValid(profile) && desiredPv().brightness==0 && !cieloWatchdogTripped){
  bleRecoveryBootPvSafe=false;
  record("BLE_RESCATE_PV_OFF_OK","OFF GATT completado; reanudar consigna actual, optica pendiente");
 }
 // Fast daytime PV restoration AFTER OFF GATT and valid current curve.
 // CH return is deferred only briefly, and PV is never allowed to bypass night OFF.
 const bool pvEarlySafe=cielo96::r314::may_recover_day_pv(millis()-bootMs,
    clockEvidenceTrusted(),cielo96::profileValid(profile),bleReady,wifiCoexistReady(),
    !cieloWatchdogTripped && !bleRecoveryExhausted && cielo96::ble_worker_snapshot().heartbeat_age_ms<15000UL,
    pvOffLastGatt!=0,clockEvidenceTrusted()&&desiredPv().brightness>0,
    otaBusy||otaTxn.phase!=OtaPhase::Idle,rescueOpen);
 if(pvControlDesired && cielo96::pvday::can_resume({
    bleRecoveryBootPvSafe,pvOffLastGatt!=0,(currentBootMarkedHealthy||pvEarlySafe),
    clockEvidenceTrusted(),cielo96::profileValid(profile),bleReady,
    otaBusy||rescueOpen||otaTxn.phase!=OtaPhase::Idle,
    cielo96::ble_worker_snapshot().heartbeat_age_ms<15000UL,
    uint8_t(clockEvidenceTrusted()&&cielo96::profileValid(profile)?desiredPv().brightness:0)})){
   bleRecoveryBootPvSafe=false;
   pvOffObligation=false;pvOffNextTry=0;pvOffInFlightSeq=0;
   cielo96::ble_set_pv_off_required(false);
   queue.cancel_pending(cielo::ble::Device::PezVerde);
   cieloPvRun=true;lastPvDesired=false;lastScheduleAt=millis()-30000UL;
   pvDayRecoveryPending=true;pvDayRecoveryStarted=millis();pvDayRecoveryAttempts++;
   pvSafety=PvSafetyState::Degraded;
   record("PV_DIA_RECUPERACION_RAPIDA",String("OFF GATT previo; recuperacion desde ")+String(millis()-bootMs)+"ms, sin esperar retorno CH; optica no verificada");
 }
 if(pvDayRecoveryPending && !cielo96::pvday::defer_ch_return(true,millis()-pvDayRecoveryStarted)){
  pvDayRecoveryPending=false;
  record("PV_DIA_RECUPERACION_LIMITE","20s sin GATT confirmado; liberar retorno CH y mantener reintentos PV");
 }
 {
  const bool trusted=clockEvidenceTrusted(),valid=cielo96::profileValid(profile);
  const auto ch=trusted&&valid?desiredCh():cielo::ChiValue{};
  const auto nextPlan315=cielo96::r315::assessNight(esp_reset_reason()==ESP_RST_POWERON||esp_reset_reason()==ESP_RST_BROWNOUT,
    cieloAlwaysOn,bootTakeover315,trusted,valid,!ch.r&&!ch.g&&!ch.b);
  if(!bootNightPlanResolved315||nextPlan315!=bootNightPlan315){
   bootNightPlan315=nextPlan315;bootNightPlanResolved315=true;
   record("RECOVERY315_BOOT_PLAN",cielo96::r315::nightPlanName(bootNightPlan315));
  }
 }
 if(cieloResumePending && cieloAlwaysOn && cielo96::r314::may_resume_curves({
    millis()-bootMs,clockEvidenceTrusted(),cielo96::profileValid(profile),bleReady,
    wifiCoexistReady(),bleReady&&cielo96::ble_worker_snapshot().heartbeat_age_ms<15000UL,
    otaBusy||otaTxn.phase!=OtaPhase::Idle,rescueOpen,cieloWatchdogTripped,
    workLight.active()||workLightPreparing||labTxEnabled()||lab.scanPending||lab.probePending,
    queue.busy()||customResumePending,
    cieloChReturnPending||cieloChAwaitResponse||chSelectiveHold,
    pvControlDesired,bleRecoveryBootPvSafe,pvOffLastGatt!=0,pvOffObligation,
    clockEvidenceTrusted() && desiredPv().brightness>0})){
  cieloResumePending=false;cieloPvRun=true;cieloChRun=true;
   if(!bootCurvesResumeMs)bootCurvesResumeMs=millis()-bootMs;
  pvControlDesired=true;
  cieloWatchdogTripped=false;cieloPvConsecutiveFailures=0;cieloChConsecutiveFailures=0;
  lastPvDesired=false;lastChDesired=false;
  cieloStartedAt=millis();lastScheduleAt=millis()-30000UL;
  record("V5_AUTO_REANUDADO","Ambas curvas reanudadas tras reloj verificado, Bluetooth vivo y OFF PV seguro; OTA observa 180s aparte");
 }
 lightingTask();
 cielo96::ble_set_pv_off_required(pvOffObligation);
 cieloTrendTick();
 // Optional history writes only while the existing LittleFS backend is writable and lighting is idle.
 if(currentBootMarkedHealthy&&!otaCandidateBoot&&clockEvidenceTrusted()&&curveFs.isLittlefs()&&curveFs.writable()&&
    !rescueOpen&&!otaBusy&&otaTxn.phase==OtaPhase::Idle&&!workLight.active()&&!workLightPreparing&&!labTxEnabled()&&!lab.scanPending&&!lab.probePending&&!queue.busy()&&
    !queue.pending(cielo::ble::Device::PezVerde)&&!queue.pending(cielo::ble::Device::Chihiros)&&!customResumePending&&
    (!pvOffObligation||(pvSafety==PvSafetyState::OffGattOk&&int32_t(pvOffNextTry-millis())>10000))&&
    !pvDisconnectInterlock&&!isolated315[0].waiting&&!isolated315[1].waiting&&!cieloChReturnPending&&!cieloWatchdogTripped&&
    !smoothTransition317&&millis()-lastScheduleAt<activeCadenceMs()-5000UL&&
    historyStore315.due(uptimeMillis64(),uint32_t(time(nullptr)))){
  size_t total=0,used=0;const bool space=esp_littlefs_info("spiffs",&total,&used)==ESP_OK&&total>=used&&total-used>=65536;
  historyStore315.checkpoint(dailyHistory314,uptimeMillis64(),uint32_t(time(nullptr)),space);
 }
 profileDeliveryTick314();
 labTick();
 chReconnectTick();
 otaPreparationTick();
 bleRecoveryTick();
 if(clockEvidenceTrusted()&&restartJournal.count){
  const uint32_t trustedNow=uint32_t(time(nullptr));
  const uint32_t upSeconds=uptimeSeconds();
  const auto&last=cielo96::restarts::at(restartJournal,restartJournal.count-1);
  const bool needsRepair=!bootEpoch || cielo96::clock_evidence::implausible_boot_epoch(last.epoch,trustedNow,upSeconds);
  if(needsRepair){
  bootEpoch=uint32_t(time(nullptr))-upSeconds;
  auto&e=restartJournal.entries[(restartJournal.head+7)%8];e.epoch=bootEpoch;
  cielo96::restarts::seal(restartJournal);restartJournalDirty=true;
  }
 }
 if(currentBootMarkedHealthy&&bleReady&&!cieloWatchdogTripped&&
    (!pvControlDesired||cieloLastSuccessfulPvAt>0)&&(!cieloAlwaysOn||cieloLastSuccessfulChAt>0)){
  if(cielo96::restarts::recovered(restartJournal,previousBootCount+1,clockEvidenceTrusted()?uint32_t(time(nullptr)):0))restartJournalDirty=true;
 }
 // Retain recent witnessed time only in RTC RAM; not in NVS.
 if(clockEvidenceTrusted() && uint32_t(millis()-rtcClockLastRefresh)>=60000UL){
  rtcClockLastRefresh=millis();
  const uint32_t epochNow=uint32_t(time(nullptr));
  rtcClockWitness.magic=0;
  rtcClockWitness.epoch=epochNow;
  rtcClockWitness.check=RTC_CLOCK_MAGIC^epochNow^0x93A714C3UL;
  rtcClockWitness.magic=RTC_CLOCK_MAGIC;
 }
 profileCheckpointTick();
 flushRestartJournal();
 flushJournal(); // nunca escribir en flash por polling de diagnóstico
 tracePhase(TracePhase::Led);statusLedTick();
 tracePhase(TracePhase::Idle);delay(3);
}
