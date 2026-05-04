#include <Arduino.h>
#include <WiFi.h>
#include "mbedtls/md.h"
#include "HTTPClient.h"
#include <NTPClient.h>
#include <WiFiUdp.h>
#include "mining.h"
#include "utils.h"
#include "monitor.h"
#include "drivers/storage/storage.h"

#ifdef NERD_NOS
#include "mining_nerdnos.h"
#include "drivers/nerd-nos/adc.h"
#endif

extern uint32_t templates;
extern uint32_t hashes;
extern uint32_t Mhashes;
extern uint32_t totalKHashes;
extern uint32_t elapsedKHs;
extern uint64_t upTime;

extern uint32_t shares; // increase if blockhash has 32 bits of zeroes
extern uint32_t valids; // increased if blockhash <= targethalfshares

extern double best_diff; // track best diff

extern monitor_data mMonitor;

//from saved config
extern TSettings Settings;
bool invertColors = false;

WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 0, 60000); // Will be set to local timezone automatically
unsigned int bitcoin_price=0;
String current_block = "793261";
global_data gData;
pool_data pData;
String poolAPIUrl;

unsigned long mTriggerUpdate = 0;
unsigned long initialMillis = millis();
unsigned long initialTime = 0;
unsigned long mPoolUpdate = 0;

// Auto-detected timezone offset in seconds
int autoTimezoneOffset = 0;
bool timezoneDetected = false;

// Function to automatically detect timezone based on IP location
bool detectTimezone() {
    if(WiFi.status() != WL_CONNECTED) {
        Serial.println("Cannot detect timezone - WiFi not connected");
        return false;
    }

    const char* timezoneApis[] = {
        "http://ip-api.com/json/?fields=status,message,timezone,offset",
        "http://worldtimeapi.org/api/ip"
    };

    HTTPClient http;
    for (size_t apiIndex = 0; apiIndex < (sizeof(timezoneApis) / sizeof(timezoneApis[0])); apiIndex++) {
        for (uint8_t attempt = 0; attempt < 2; attempt++) {
            Serial.println("Detecting timezone from IP location...");
            Serial.println("Timezone API: " + String(timezoneApis[apiIndex]) + " (try " + String(attempt + 1) + ")");

            http.begin(timezoneApis[apiIndex]);
            http.setTimeout(5000);
            int httpCode = http.GET();

            if (httpCode == HTTP_CODE_OK) {
                String payload = http.getString();
                DynamicJsonDocument doc(1024);
                DeserializationError err = deserializeJson(doc, payload);

                if (!err) {
                    int detectedOffset = 0;
                    bool hasOffset = false;
                    String timezone = "Unknown";
                    bool dstKnown = false;
                    bool isDst = false;

                    if (doc.containsKey("raw_offset")) {
                        int rawOffset = doc["raw_offset"].as<int>();
                        int dstOffset = doc["dst_offset"] | 0;
                        detectedOffset = rawOffset + dstOffset;
                        hasOffset = true;
                        timezone = doc["timezone"] | "Unknown";
                        dstKnown = doc.containsKey("dst");
                        if (dstKnown) {
                            isDst = doc["dst"].as<bool>();
                        }
                    } else if (String(doc["status"] | "") == "success" && doc.containsKey("offset")) {
                        detectedOffset = doc["offset"].as<int>();
                        hasOffset = true;
                        timezone = doc["timezone"] | "Unknown";
                    }

                    if (hasOffset) {
                        autoTimezoneOffset = detectedOffset;
                        timezoneDetected = true;

                        Serial.println("Timezone detected: " + timezone);
                        Serial.println("Offset: " + String(autoTimezoneOffset) + " seconds");
                        if (dstKnown) {
                            Serial.println("DST active: " + String(isDst ? "Yes" : "No"));
                        }

                        http.end();
                        return true;
                    }

                    Serial.println("Timezone payload missing required fields");
                } else {
                    Serial.println("Failed to parse timezone payload: " + String(err.c_str()));
                }
            } else {
                Serial.println("Failed to detect timezone, HTTP code: " + String(httpCode));
                if (httpCode < 0) {
                    Serial.println("HTTP error: " + HTTPClient::errorToString(httpCode));
                }
            }

            http.end();
            delay(250);
        }
    }

    // Fallback to UTC if detection fails
    Serial.println("Using UTC as fallback");
    autoTimezoneOffset = 0;
    timezoneDetected = false;
    return false;
}


// Function to force an immediate NTP update
void forceNTPUpdate() {
    if(WiFi.status() == WL_CONNECTED) {
        // Detect timezone if not already done
        if (!timezoneDetected) {
            detectTimezone();
        }

        // Force update the time with detected timezone
        timeClient.setTimeOffset(autoTimezoneOffset);
        if(timeClient.update()) {
            initialTime = timeClient.getEpochTime();
            mTriggerUpdate = millis();
            Serial.println("Forced NTP update with auto-detected timezone");
        } else {
            Serial.println("Failed to force NTP update");
        }
    } else {
        Serial.println("Cannot force NTP update - WiFi not connected");
    }
}

void setup_monitor(void){
    /******** TIME SETUP (AUTO-DETECT) *****/

    timeClient.begin();

    // Automatically detect timezone based on IP location
    if (detectTimezone()) {
        timeClient.setTimeOffset(autoTimezoneOffset);
        Serial.println("TimeClient setup done with auto-detected timezone");
    } else {
        timeClient.setTimeOffset(0);
        Serial.println("TimeClient setup done (UTC fallback)");
    }
#ifdef NERDMINER_T_HMI
    poolAPIUrl = getPoolAPIUrl();
    Serial.println("poolAPIUrl: " + poolAPIUrl);
#endif
}

unsigned long mGlobalUpdate =0;

void updateGlobalData(void){

    if((mGlobalUpdate == 0) || (millis() - mGlobalUpdate > UPDATE_Global_min * 60 * 1000)){

        if (WiFi.status() != WL_CONNECTED) return;

        //Make first API call to get global hash and current difficulty
        HTTPClient http;
        try {
        http.begin(getGlobalHash);
        int httpCode = http.GET();

        if (httpCode == HTTP_CODE_OK) {
            String payload = http.getString();

            DynamicJsonDocument doc(1024);
            deserializeJson(doc, payload);
            String temp = "";
            if (doc.containsKey("currentHashrate")) temp = String(doc["currentHashrate"].as<float>());
            if(temp.length()>18 + 3) //Exahashes more than 18 digits + 3 digits decimals
              gData.globalHash = temp.substring(0,temp.length()-18 - 3);
            if (doc.containsKey("currentDifficulty")) temp = String(doc["currentDifficulty"].as<float>());
            if(temp.length()>10 + 3){ //Terahash more than 10 digits + 3 digit decimals
              temp = temp.substring(0,temp.length()-10 - 3);
              gData.difficulty = temp.substring(0,temp.length()-2) + "." + temp.substring(temp.length()-2,temp.length()) + "T";
            }
            doc.clear();

            mGlobalUpdate = millis();
        }
        http.end();


        //Make third API call to get fees
        http.begin(getFees);
        httpCode = http.GET();

        if (httpCode == HTTP_CODE_OK) {
            String payload = http.getString();

            DynamicJsonDocument doc(1024);
            deserializeJson(doc, payload);
            String temp = "";
            if (doc.containsKey("halfHourFee")) gData.halfHourFee = doc["halfHourFee"].as<int>();
#ifdef NERDMINER_T_HMI
            if (doc.containsKey("fastestFee"))  gData.fastestFee = doc["fastestFee"].as<int>();
            if (doc.containsKey("hourFee"))     gData.hourFee = doc["hourFee"].as<int>();
            if (doc.containsKey("economyFee"))  gData.economyFee = doc["economyFee"].as<int>();
            if (doc.containsKey("minimumFee"))  gData.minimumFee = doc["minimumFee"].as<int>();
#endif
            doc.clear();

            mGlobalUpdate = millis();
        }

        http.end();
        } catch(...) {
          http.end();
        }
    }
}

unsigned long mHeightUpdate = 0;

String getBlockHeight(void){

    if((mHeightUpdate == 0) || (millis() - mHeightUpdate > UPDATE_Height_min * 60 * 1000)){

        if (WiFi.status() != WL_CONNECTED) return current_block;

        HTTPClient http;
        try {
        http.begin(getHeightAPI);
        int httpCode = http.GET();

        if (httpCode == HTTP_CODE_OK) {
            String payload = http.getString();
            payload.trim();

            current_block = payload;

            mHeightUpdate = millis();
        }
        http.end();
        } catch(...) {
          http.end();
        }
    }

  return current_block;
}

unsigned long mBTCUpdate = 0;

String getBTCprice(void) {
  // Check if the price needs to be updated
  if ((mBTCUpdate == 0) || (millis() - mBTCUpdate > UPDATE_BTC_min * 60 * 1000)) {
      // Ensure WiFi is connected
      if (WiFi.status() != WL_CONNECTED) {
          return (String(bitcoin_price) + "$");
      }

      HTTPClient http;
      try {
          // Use the new API endpoint
          http.begin(getBTCAPI);
          int httpCode = http.GET();

          if (httpCode == HTTP_CODE_OK) {
              String payload = http.getString();

              // Parse the JSON response
              DynamicJsonDocument doc(2048); // Increase size if needed
              deserializeJson(doc, payload);

              // Extract the Bitcoin price from the new API response
              if (doc.containsKey("quotes") && doc["quotes"].containsKey("USD")) {
                  bitcoin_price = doc["quotes"]["USD"]["price"].as<double>();
              }

              doc.clear();

              // Update the last fetch time
              mBTCUpdate = millis();
          }

          http.end();
      } catch (...) {
          http.end();
      }
  }

  // Return the price as a string with a "$" suffix
  return (String(bitcoin_price) + "$");
}

void getTime(unsigned long* currentHours, unsigned long* currentMinutes, unsigned long* currentSeconds){

  //Check if need an NTP call to check current time
  if((mTriggerUpdate == 0) || (millis() - mTriggerUpdate > UPDATE_PERIOD_h * 60 * 60 * 1000)){ //60 sec. * 60 min * 1000ms
    if(WiFi.status() == WL_CONNECTED) {
        // Re-detect timezone periodically (in case DST changed)
        if (!timezoneDetected || (millis() - mTriggerUpdate > 24 * 60 * 60 * 1000)) { // Re-check every 24 hours
            detectTimezone();
        }

        // Update time with auto-detected timezone
        timeClient.setTimeOffset(autoTimezoneOffset);
        if(timeClient.update()) {
            mTriggerUpdate = millis(); //NTP call to get current time
            initialTime = timeClient.getEpochTime(); // Guarda la hora inicial (en segundos desde 1970)
            Serial.println("TimeClient NTP update with local time");
        }
    }
  }

  unsigned long elapsedTime = (millis() - mTriggerUpdate) / 1000; // Tiempo transcurrido en segundos
  unsigned long currentTime = initialTime + elapsedTime; // La hora actual

  // convierte la hora actual en horas, minutos y segundos
  *currentHours = currentTime % 86400 / 3600;
  *currentMinutes = currentTime % 3600 / 60;
  *currentSeconds = currentTime % 60;
}

String getDate(){

  unsigned long elapsedTime = (millis() - mTriggerUpdate) / 1000; // Tiempo transcurrido en segundos
  unsigned long currentTime = initialTime + elapsedTime; // La hora actual

  // Convierte la hora actual (epoch time) en una estructura tm
  struct tm *tm = localtime((time_t *)&currentTime);

  int year = tm->tm_year + 1900; // tm_year es el número de años desde 1900
  int month = tm->tm_mon + 1;    // tm_mon es el mes del año desde 0 (enero) hasta 11 (diciembre)
  int day = tm->tm_mday;         // tm_mday es el día del mes

  char currentDate[20];
  sprintf(currentDate, "%02d/%02d/%04d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);

  return String(currentDate);
}

String getTime(void){
  unsigned long currentHours, currentMinutes, currentSeconds;
  getTime(&currentHours, &currentMinutes, &currentSeconds);

  char LocalHour[10];
  sprintf(LocalHour, "%02d:%02d", currentHours, currentMinutes);

  String mystring(LocalHour);
  return LocalHour;
}

#ifdef NERD_NOS
String getCurrentHashRate(unsigned long mElapsed) {
  // we have too little space for 2 digits after the decimal point
  return String(nerdnos_get_avg_hashrate(), 1);
}

String getCurrentTemperature() {
  return String(nerdnos_get_temperature(), 2);
}

String getCurrentVCore() {
  return String(nerdnos_get_vcore(), 0);
}
#else
String getCurrentHashRate(unsigned long mElapsed)
{
  return String((1.0 * (elapsedKHs * 1000)) / mElapsed, 2);
}

String getCurrentTemperature() {
  return String(0.0, 2);
}

String getCurrentVCore() {
  return String(0.0, 0);
}
#endif

mining_data getMiningData(unsigned long mElapsed)
{
  mining_data data;

  char best_diff_string[16] = {0};
  suffix_string(best_diff, best_diff_string, 16, 4);

  char timeMining[15] = {0};
  uint64_t secElapsed = upTime + (esp_timer_get_time() / 1000000);
  int days = secElapsed / 86400;
  int hours = (secElapsed - (days * 86400)) / 3600;               // Number of seconds in an hour
  int mins = (secElapsed - (days * 86400) - (hours * 3600)) / 60; // Remove the number of hours and calculate the minutes.
  int secs = secElapsed - (days * 86400) - (hours * 3600) - (mins * 60);
  sprintf(timeMining, "%01d  %02d:%02d:%02d", days, hours, mins, secs);

  data.completedShares = shares;
  data.totalMHashes = Mhashes;
  data.totalKHashes = totalKHashes;
  data.currentHashRate = getCurrentHashRate(mElapsed);
  data.currentTemperature = getCurrentTemperature();
  data.vcore = getCurrentVCore();
  data.templates = templates;
  data.bestDiff = best_diff_string;
  data.timeMining = timeMining;
  data.valids = valids;
#ifdef NERD_NOS
  data.temp = data.currentTemperature;
#else
  data.temp = String(temperatureRead(), 0);
#endif
  data.currentTime = getTime();

  return data;
}

clock_data getClockData(unsigned long mElapsed)
{
  clock_data data;

  data.completedShares = shares;
  data.totalKHashes = totalKHashes;
  data.currentHashRate = getCurrentHashRate(mElapsed);
  data.btcPrice = getBTCprice();
  data.blockHeight = getBlockHeight();
  data.currentTime = getTime();
  data.currentDate = getDate();

  return data;
}

clock_data_t getClockData_t(unsigned long mElapsed)
{
  clock_data_t data;

  data.valids = valids;
  data.currentHashRate = getCurrentHashRate(mElapsed);
  getTime(&data.currentHours, &data.currentMinutes, &data.currentSeconds);

  return data;
}

coin_data getCoinData(unsigned long mElapsed)
{
  coin_data data;

  updateGlobalData(); // Update gData vars asking mempool APIs

  data.completedShares = shares;
  data.totalKHashes = totalKHashes;
  data.currentHashRate = getCurrentHashRate(mElapsed);
  data.btcPrice = getBTCprice();
  data.currentTime = getTime();
#ifdef NERDMINER_T_HMI
  data.hourFee = String(gData.hourFee);
  data.fastestFee = String(gData.fastestFee);
  data.economyFee = String(gData.economyFee);
  data.minimumFee = String(gData.minimumFee);
#endif
  data.halfHourFee = String(gData.halfHourFee) + " sat/vB";
  data.netwrokDifficulty = gData.difficulty;
  data.globalHashRate = gData.globalHash;
  data.blockHeight = getBlockHeight();

  unsigned long currentBlock = data.blockHeight.toInt();
  unsigned long remainingBlocks = (((currentBlock / HALVING_BLOCKS) + 1) * HALVING_BLOCKS) - currentBlock;
  data.progressPercent = (HALVING_BLOCKS - remainingBlocks) * 100 / HALVING_BLOCKS;
  data.remainingBlocks = String(remainingBlocks) + " BLOCKS";

  return data;
}

String getPoolAPIUrl(void) {
    poolAPIUrl = String(getPublicPool);
    if (Settings.PoolAddress == "public-pool.io") {
        poolAPIUrl = "https://public-pool.io:40557/api/client/";
    }
    else {
        if (Settings.PoolAddress == "nerdminers.org") {
            poolAPIUrl = "https://pool.nerdminers.org/users/";
        }
        else {
            switch (Settings.PoolPort) {
                case 3333:
                    if (Settings.PoolAddress == "pool.sethforprivacy.com")
                        poolAPIUrl = "https://pool.sethforprivacy.com/api/client/";
                    // Add more cases for other addresses with port 3333 if needed
                    break;
                case 2018:
                    // Local instance of public-pool.io on Umbrel or Start9
                    poolAPIUrl = "http://" + Settings.PoolAddress + ":2019/api/client/";
                    break;
                default:
                    poolAPIUrl = String(getPublicPool);
                    break;
            }
        }
    }
    return poolAPIUrl;
}

pool_data getPoolData(void){
    //pool_data pData;
    if((mPoolUpdate == 0) || (millis() - mPoolUpdate > UPDATE_POOL_min * 60 * 1000)){
        if (WiFi.status() != WL_CONNECTED) return pData;
        //Make first API call to get global hash and current difficulty
        HTTPClient http;
        http.setReuse(true);
        try {
          String btcWallet = Settings.BtcWallet;
          // Serial.println(btcWallet);
          if (btcWallet.indexOf(".")>0) btcWallet = btcWallet.substring(0,btcWallet.indexOf("."));
#ifdef NERDMINER_T_HMI
          Serial.println("Pool API : " + poolAPIUrl+btcWallet);
          http.begin(poolAPIUrl+btcWallet);
#else
          http.begin(String(getPublicPool)+btcWallet);
#endif
          int httpCode = http.GET();
          if (httpCode == HTTP_CODE_OK) {
              String payload = http.getString();
              // Serial.println(payload);
              StaticJsonDocument<300> filter;
              filter["bestDifficulty"] = true;
              filter["workersCount"] = true;
              filter["workers"][0]["sessionId"] = true;
              filter["workers"][0]["hashRate"] = true;
              DynamicJsonDocument doc(2048);
              deserializeJson(doc, payload, DeserializationOption::Filter(filter));
              //Serial.println(serializeJsonPretty(doc, Serial));
              if (doc.containsKey("workersCount")) pData.workersCount = doc["workersCount"].as<int>();
              const JsonArray& workers = doc["workers"].as<JsonArray>();
              float totalhashs = 0;
              for (const JsonObject& worker : workers) {
                totalhashs += worker["hashRate"].as<double>();
                /* Serial.print(worker["sessionId"].as<String>()+": ");
                Serial.print(" - "+worker["hashRate"].as<String>()+": ");
                Serial.println(totalhashs); */
              }
              char totalhashs_s[16] = {0};
              suffix_string(totalhashs, totalhashs_s, 16, 0);
              pData.workersHash = String(totalhashs_s);

              double temp;
              if (doc.containsKey("bestDifficulty")) {
              temp = doc["bestDifficulty"].as<double>();
              char best_diff_string[16] = {0};
              suffix_string(temp, best_diff_string, 16, 0);
              pData.bestDifficulty = String(best_diff_string);
              }
              doc.clear();
              mPoolUpdate = millis();
              Serial.println("\n####### Pool Data OK!");
          } else {
              Serial.println("\n####### Pool Data HTTP Error!");
              /* Serial.println(httpCode);
              String payload = http.getString();
              Serial.println(payload); */
              // mPoolUpdate = millis();
              pData.bestDifficulty = "P";
              pData.workersHash = "E";
              pData.workersCount = 0;
              http.end();
              return pData;
          }
          http.end();
        } catch(...) {
          Serial.println("####### Pool Error!");
          // mPoolUpdate = millis();
          pData.bestDifficulty = "P";
          pData.workersHash = "Error";
          pData.workersCount = 0;
          http.end();
          return pData;
        }
    }
    return pData;
}
