#include <Wire.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <BLEClient.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>

#define MPU_SERVICE_UUID        "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define MPU_CHARACTERISTIC_UUID "12345678-1234-1234-1234-123456789abd"
#define MAX_SERVICE_UUID        "aa11bb22-1234-1234-1234-aa11bb22cc33"
#define MAX_CHARACTERISTIC_UUID "bb22cc33-1234-1234-1234-bb22cc33dd44"

#define MPU_ADDR 0x68

BLEServer* pServer = NULL;
BLECharacteristic* pCharacteristic = NULL;
bool phoneConnected = false;

BLEClient* pClient = NULL;
BLERemoteCharacteristic* pRemoteCharacteristic = NULL;
bool maxConnected = false;
bool doScan = true;
bool doConnect = false;
BLEAdvertisedDevice* targetDevice = nullptr;

int remoteHR = 0;
int remoteSpo2 = 0;

// ========== 卡尔曼滤波 ==========
class KalmanFilter {
public:
  float Q = 0.01;  // 调大让呼吸信号通过
  float R = 0.1;
  float P = 1.0;
  float x = 0.0;

  float update(float m) {
    P += Q;
    float K = P / (P + R);
    x += K * (m - x);
    P *= (1 - K);
    return x;
  }
};

KalmanFilter kfPitch;

// ========== 采样参数 ==========
#define SAMPLE_RATE     10          // MPU6050 姿态 & Piezo 更新频率（Hz）
float breathRPM = 0;                // 呼吸频率（由Piezo胸口呼吸提供）
unsigned long lastSampleTime = 0;

// ========== 翻身检测 ==========
#define TURN_THRESHOLD  30.0
#define TURN_IGNORE_MS  4000
float lastPitch = 0;
bool isTurning = false;
unsigned long turnTime = 0;

// ========== Piezo 胸口呼吸（GPIO1）==========
#define PIEZO_PIN        1          // 压电薄膜接入的 ADC 引脚
#define PIEZO_WIN_SIZE   50         // 去直流滑动窗口点数（约5秒）
#define PIEZO_THRESH     20.0f      // 上升沿阈值（根据实际波形可调）
int   piezoHistory[PIEZO_WIN_SIZE] = {0};
int   piezoIndex = 0;
long  piezoSum = 0;
float lastPiezoAC = 0;
unsigned long lastBreathPeakTime = 0;

// 呼吸幅度平滑
#define AMP_AVG_SIZE 5
float ampHistory[AMP_AVG_SIZE] = {0};
int   ampHistIndex = 0;
float smoothAmplitude = 0;          // 胸口呼吸幅度（由Piezo计算）

// ========== 热敏电阻 鼻孔呼吸（GPIO2，10k NTC）==========
// 接线：3V3 → 10k 固定电阻 → GPIO2；GPIO2 → 热敏电阻 → GND
#define THERM_PIN          2
#define THERM_WIN_SIZE     50
int   thermHistory[THERM_WIN_SIZE] = {0};
int   thermIndex = 0;
long  thermSum = 0;
float thermAC = 0;                  // 去直流后的鼻孔气流波动
#define NASAL_AMP_THRESH   15.0f     // 鼻孔呼吸存在判定：近期幅度超过此值认为有呼吸
int   nasalPresence = 0;            // 0=无/弱，1=有（仅存在检测）

// ========== BLE发送计时 ==========
unsigned long lastBLESendTime = 0;
#define BLE_SEND_INTERVAL 5000

// ========== MAX通知回调 ==========
void notifyCallback(BLERemoteCharacteristic* pChar, uint8_t* pData, size_t length, bool isNotify) {
  String value = String((char*)pData).substring(0, length);
  Serial.print("📥 从MAX收到: "); Serial.println(value);

  if (value.indexOf("HR:") >= 0) {
    int hrIdx = value.indexOf("HR:") + 3;
    remoteHR = value.substring(hrIdx).toInt();
  }
  if (value.indexOf("SpO2:") >= 0) {
    int spo2Idx = value.indexOf("SpO2:") + 5;
    remoteSpo2 = value.substring(spo2Idx).toInt();
  }
}

// ========== 扫描回调 ==========
class MyAdvertisedDeviceCallbacks: public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice advertisedDevice) {
    if (advertisedDevice.getName() == "ESP32-MAX") {
      Serial.println("✅ 找到ESP32-MAX");
      BLEDevice::getScan()->stop();
      targetDevice = new BLEAdvertisedDevice(advertisedDevice);
      doConnect = true;
    }
  }
};

// ========== 连接MAX ==========
void connectToMAX() {
  Serial.println("🔗 开始连接ESP32-MAX...");
  pClient = BLEDevice::createClient();
  pClient->connect(targetDevice);
  delay(1000);
  Serial.println("✅ 已连接ESP32-MAX");

  BLERemoteService* pService = pClient->getService(MAX_SERVICE_UUID);
  if (pService == nullptr) {
    Serial.println("❌ 找不到MAX的服务");
    pClient->disconnect();
    maxConnected = false;
    doConnect = false;
    doScan = true;
    return;
  }

  pRemoteCharacteristic = pService->getCharacteristic(MAX_CHARACTERISTIC_UUID);
  if (pRemoteCharacteristic == nullptr) {
    Serial.println("❌ 找不到MAX的特征");
    pClient->disconnect();
    maxConnected = false;
    doConnect = false;
    doScan = true;
    return;
  }

  if (pRemoteCharacteristic->canNotify()) {
    pRemoteCharacteristic->registerForNotify(notifyCallback);
    Serial.println("✅ 订阅MAX通知成功");
  }

  maxConnected = true;
  doConnect = false;
  doScan = false;
}

// ========== 手机连接回调 ==========
class MyServerCallbacks: public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) {
    phoneConnected = true;
    Serial.println("✅ 手机已连接");
  }
  void onDisconnect(BLEServer* pServer) {
    phoneConnected = false;
    Serial.println("❌ 手机已断开");
    pServer->startAdvertising();
  }
};

void setup() {
  Serial.begin(115200);
  Wire.begin(8, 9);
  delay(1000);

  // ADC 配置（Piezo + Thermistor）
  analogReadResolution(12);
  pinMode(PIEZO_PIN, INPUT);
  pinMode(THERM_PIN, INPUT);

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0);
  Wire.endTransmission(true);
  Serial.println("✅ MPU6050 ready");

  BLEDevice::init("ESP32-MPU");

  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());

  BLEService *pService = pServer->createService(MPU_SERVICE_UUID);
  pCharacteristic = pService->createCharacteristic(
    MPU_CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_NOTIFY
  );
  pCharacteristic->addDescriptor(new BLE2902());
  pService->start();

  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(MPU_SERVICE_UUID);
  BLEDevice::startAdvertising();
  Serial.println("🔍 手机可以连接了");

  BLEScan* pScan = BLEDevice::getScan();
  pScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pScan->setActiveScan(true);
  pScan->start(10, false);
  Serial.println("🔍 扫描ESP32-MAX...");
}

void loop() {
  if (doConnect) {
    connectToMAX();
    return;
  }

  if (!maxConnected && doScan) {
    Serial.println("🔍 重新扫描ESP32-MAX...");
    BLEDevice::getScan()->start(5, false);
    doScan = false;
    delay(5000);
    doScan = true;
  }

  if (millis() - lastSampleTime < (1000 / SAMPLE_RATE)) return;
  lastSampleTime = millis();

  // ========== 读MPU6050 ==========
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  Wire.endTransmission(false);
  Wire.requestFrom(MPU_ADDR, 6, true);

  int16_t ax = Wire.read() << 8 | Wire.read();
  int16_t ay = Wire.read() << 8 | Wire.read();
  int16_t az = Wire.read() << 8 | Wire.read();

  float axG = ax / 16384.0;
  float ayG = ay / 16384.0;
  float azG = az / 16384.0;

  float rawPitch = atan2(ayG, sqrt(axG*axG + azG*azG)) * 180.0 / PI;
  float pitch = kfPitch.update(rawPitch);

  // ========== 翻身检测 ==========
  float pitchDelta = abs(pitch - lastPitch);
  if (pitchDelta > TURN_THRESHOLD) {
    isTurning = true;
    turnTime = millis();
    Serial.println("🔄 翻身，暂停采集");
  }
  lastPitch = pitch;

  if (isTurning) {
    if (millis() - turnTime > TURN_IGNORE_MS) {
      isTurning = false;
      Serial.println("✅ 恢复采集");
    } else {
      return;
    }
  }

  // ========== 读 Piezo 胸口呼吸 ==========
  int piezoRaw = analogRead(PIEZO_PIN);

  // 去直流：滑动窗口平均
  piezoSum -= piezoHistory[piezoIndex];
  piezoHistory[piezoIndex] = piezoRaw;
  piezoSum += piezoRaw;
  piezoIndex = (piezoIndex + 1) % PIEZO_WIN_SIZE;

  float piezoMean = (float)piezoSum / (float)PIEZO_WIN_SIZE;
  float piezoAC = piezoRaw - piezoMean;

  // 记录当前周期内的最大/最小值，用于计算呼吸幅度
  static float cycleMax = 0;
  static float cycleMin = 0;
  if (piezoAC > cycleMax) cycleMax = piezoAC;
  if (piezoAC < cycleMin) cycleMin = piezoAC;

  // 简单上升沿触发：从阈值以下跨过阈值以上，视为一次呼吸峰
  bool rising = (piezoAC > lastPiezoAC);
  if (rising && lastPiezoAC <= PIEZO_THRESH && piezoAC > PIEZO_THRESH) {
    unsigned long now = millis();
    if (lastBreathPeakTime > 0) {
      float intervalSec = (now - lastBreathPeakTime) / 1000.0f;
      // 合理的呼吸周期范围：0.8s–10s（6–75 次/分）
      if (intervalSec > 0.8f && intervalSec < 10.0f) {
        breathRPM = 60.0f / intervalSec;
      }
    }
    lastBreathPeakTime = now;

    // 计算单次呼吸幅度并做滑动平均
    float breathAmplitude = cycleMax - cycleMin;
    cycleMax = 0;
    cycleMin = 0;

    ampHistory[ampHistIndex] = breathAmplitude;
    ampHistIndex = (ampHistIndex + 1) % AMP_AVG_SIZE;

    float sum = 0;
    for (int i = 0; i < AMP_AVG_SIZE; i++) sum += ampHistory[i];
    smoothAmplitude = sum / AMP_AVG_SIZE;
  }
  lastPiezoAC = piezoAC;

  // ========== 读热敏电阻 鼻孔呼吸 ==========
  int thermRaw = analogRead(THERM_PIN);
  thermSum -= thermHistory[thermIndex];
  thermHistory[thermIndex] = thermRaw;
  thermSum += thermRaw;
  thermIndex = (thermIndex + 1) % THERM_WIN_SIZE;

  float thermMean = (float)thermSum / (float)THERM_WIN_SIZE;
  thermAC = thermRaw - thermMean;

  // 近期幅度（用于存在检测）
  float thermMin = thermHistory[0], thermMax = thermHistory[0];
  for (int i = 1; i < THERM_WIN_SIZE; i++) {
    float v = (float)thermHistory[i] - thermMean;
    if (v < thermMin) thermMin = v;
    if (v > thermMax) thermMax = v;
  }
  float thermAmp = thermMax - thermMin;
  nasalPresence = (thermAmp > NASAL_AMP_THRESH) ? 1 : 0;

  // ========== 串口调试 ==========
  Serial.print("RR:"); Serial.print(breathRPM, 1);
  Serial.print(" Amp:"); Serial.print(smoothAmplitude, 2);
  Serial.print(" Nasal:"); Serial.print(nasalPresence);
  Serial.print(" HR:"); Serial.print(remoteHR);
  Serial.print(" SpO2:"); Serial.println(remoteSpo2);

  // ========== BLE发送给手机（每5秒）==========
  if (millis() - lastBLESendTime >= BLE_SEND_INTERVAL && phoneConnected) {
    lastBLESendTime = millis();
    String payload = "HR:" + String(remoteHR) +
                     " SpO2:" + String(remoteSpo2) +
                     " RR:" + String(breathRPM, 1) +
                     " Amp:" + String(smoothAmplitude, 2) +
                     " Nasal:" + String(nasalPresence);
    pCharacteristic->setValue(payload.c_str());
    pCharacteristic->notify();
    Serial.print("📤 发给手机: "); Serial.println(payload);
  }
}