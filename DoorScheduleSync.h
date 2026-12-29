#pragma once
#include <cJSON.h>
#include <math.h>

// HTTPS e parsing ficam no worker; EEPROM, relógio e relé ficam na tarefa local.
struct ScheduleSnapshot {
  DoorSchedule value;
  uint32_t revision, generation;
  bool localChange, clockSynced;
};
struct ScheduleUpdate {
  DoorSchedule value;
  uint32_t revision, generation;
};
QueueHandle_t scheduleSnapshotQueue = nullptr;
QueueHandle_t scheduleUpdateQueue = nullptr;
uint32_t scheduleRevision = 0, scheduleGeneration = 0;
bool scheduleLocalChange = false;

bool equalSchedule(const DoorSchedule &a, const DoorSchedule &b) {
  return a.enabled == b.enabled && a.openHour == b.openHour && a.openMinute == b.openMinute &&
    a.closeHour == b.closeHour && a.closeMinute == b.closeMinute && a.utcOffset == b.utcOffset;
}
void publishScheduleSnapshot() {
  if (!scheduleSnapshotQueue) return;
  ScheduleSnapshot snapshot = {doorSchedule, scheduleRevision, scheduleGeneration, scheduleLocalChange, clockValid()};
  xQueueOverwrite(scheduleSnapshotQueue, &snapshot);
}
bool startDoorScheduleSync() {
  scheduleSnapshotQueue = xQueueCreate(1, sizeof(ScheduleSnapshot));
  scheduleUpdateQueue = xQueueCreate(1, sizeof(ScheduleUpdate));
  if (!scheduleSnapshotQueue || !scheduleUpdateQueue) {
    Serial.println("[AGENDA] Sem memoria para sincronizacao");
    return false;
  }
  publishScheduleSnapshot();
  return true;
}
void markLocalDoorScheduleChange() {
  ++scheduleGeneration;
  scheduleLocalChange = true;
  publishScheduleSnapshot();
}
bool persistDoorSchedule(const DoorSchedule &value) {
  const int address = sizeof(DeviceConfig) + sizeof(NetworkConfig);
  EEPROM.put(address, value);
  if (!EEPROM.commit()) {
    // Restaura também o buffer: outro saveConfig não deve gravar a edição recusada.
    EEPROM.put(address, doorSchedule);
    Serial.println("[AGENDA] Falha ao persistir; configuracao nao aplicada");
    return false;
  }
  doorSchedule = value;
  return true;
}
void processDoorScheduleSync() {
  if (!scheduleUpdateQueue) return;
  ScheduleUpdate update;
  if (xQueueReceive(scheduleUpdateQueue, &update, 0) == pdTRUE && update.generation == scheduleGeneration) {
    if (!equalSchedule(doorSchedule, update.value)) {
      if (!persistDoorSchedule(update.value)) return;
    }
    scheduleRevision = update.revision;
    scheduleLocalChange = false;
    lastDoorCheck = millis() - 1000UL;
    updateDoorSchedule();
  }
  publishScheduleSnapshot();
}
String scheduleJSON(const DoorSchedule &s) {
  char buffer[140];
  snprintf(buffer, sizeof(buffer), "{\"enabled\":%s,\"opensAt\":\"%02u:%02u\",\"closesAt\":\"%02u:%02u\",\"utcOffset\":%d}",
    s.enabled ? "true" : "false", s.openHour, s.openMinute, s.closeHour, s.closeMinute, s.utcOffset);
  return String(buffer);
}
bool parseScheduleTime(const cJSON *item, uint8_t &hour, uint8_t &minute) {
  if (!cJSON_IsString(item) || !item->valuestring) return false;
  const char *s = item->valuestring;
  if (strlen(s) != 5 || s[2] != ':' || s[0] < '0' || s[0] > '2' || s[1] < '0' || s[1] > '9' ||
      s[3] < '0' || s[3] > '5' || s[4] < '0' || s[4] > '9') return false;
  hour = (s[0] - '0') * 10 + s[1] - '0'; minute = (s[3] - '0') * 10 + s[4] - '0';
  return hour < 24;
}
bool parseScheduleRevision(const cJSON *item, uint32_t &value) {
  if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > 4294967295.0 || floor(item->valuedouble) != item->valuedouble) return false;
  value = (uint32_t)item->valuedouble;
  return true;
}
bool parseSchedule(const cJSON *item, DoorSchedule &value) {
  if (!cJSON_IsObject(item)) return false;
  const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(item, "enabled");
  const cJSON *offset = cJSON_GetObjectItemCaseSensitive(item, "utcOffset");
  if (!cJSON_IsBool(enabled) || !cJSON_IsNumber(offset) || offset->valuedouble < -12 || offset->valuedouble > 14 ||
      floor(offset->valuedouble) != offset->valuedouble) return false;
  if (!parseScheduleTime(cJSON_GetObjectItemCaseSensitive(item, "opensAt"), value.openHour, value.openMinute) ||
      !parseScheduleTime(cJSON_GetObjectItemCaseSensitive(item, "closesAt"), value.closeHour, value.closeMinute) ||
      (value.openHour == value.closeHour && value.openMinute == value.closeMinute)) return false;
  value.magic = SCHEDULE_MAGIC; value.enabled = cJSON_IsTrue(enabled) ? 1 : 0; value.utcOffset = (int8_t)offset->valuedouble;
  return true;
}
void syncDoorSchedule() {
  ScheduleSnapshot snapshot;
  if (!scheduleSnapshotQueue || xQueuePeek(scheduleSnapshotQueue, &snapshot, 0) != pdTRUE) return;
  String response;
  bool fetchDesired = true;
  if (snapshot.localChange) {
    String body = "{\"id\":\"" + getDeviceID() + "\",\"expectedRevision\":" + String(snapshot.revision) +
      ",\"schedule\":" + scheduleJSON(snapshot.value) + "}";
    int code = apiRequest("POST", "/door-schedule/local", body, response);
    if (code == 200) {
      cJSON *root = response.length() <= 2048 ? cJSON_Parse(response.c_str()) : nullptr;
      ScheduleUpdate update = {snapshot.value, 0, snapshot.generation};
      if (root && parseScheduleRevision(cJSON_GetObjectItemCaseSensitive(root, "revision"), update.revision)) {
        xQueueOverwrite(scheduleUpdateQueue, &update);
        fetchDesired = false;
      }
      cJSON_Delete(root);
    } else if (code != 409) return;
    // Em conflito, a revisão já salva na central prevalece sobre a edição desatualizada.
  }
  if (fetchDesired) {
    int code = apiRequest("GET", "/door-schedule?id=" + getDeviceID(), "", response);
    if (code != 200) return; // servidor antigo: não altera o funcionamento local
    cJSON *root = response.length() <= 2048 ? cJSON_Parse(response.c_str()) : nullptr;
    ScheduleUpdate update = {{}, 0, snapshot.generation};
    if (root && parseScheduleRevision(cJSON_GetObjectItemCaseSensitive(root, "revision"), update.revision)) {
      const cJSON *desired = cJSON_GetObjectItemCaseSensitive(root, "schedule");
      if (update.revision > 0 && parseSchedule(desired, update.value)) xQueueOverwrite(scheduleUpdateQueue, &update);
    }
    cJSON_Delete(root);
  }
  // Relata somente o snapshot realmente aplicado pela tarefa local, nunca a resposta do GET.
  String body = "{\"id\":\"" + getDeviceID() + "\",\"revision\":" + String(snapshot.revision) +
    ",\"clockSynced\":" + String(snapshot.clockSynced ? "true" : "false") + ",\"schedule\":" + scheduleJSON(snapshot.value) + "}";
  apiRequest("POST", "/door-schedule", body, response);
}
