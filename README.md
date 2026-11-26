# 🎛️ Gardasoft CC320 El Terminali (ESP8266)

Bu proje; endüstriyel aydınlatma ve zamanlama kontrolcüsü olan **Gardasoft CC320** cihazını sahada bilgisayara gerek kalmadan kablosuz (Wi-Fi) üzerinden kontrol etmek, 8 kanal parametrelerini (Gecikme/Delay, Pals/Pulse Width, Tetikleyici/Trigger, Enkoder/Encoder) düzenlemek ve canlı enkoder değerlerini izlemek için geliştirilmiş taşınabilir bir **el terminali** yazılımıdır.

---

## 🚀 Özellikler

- **Kablosuz Bağlantı:** Dahili **WiFiManager** portalı sayesinde kodda Wi-Fi bilgisi girmeye gerek kalmadan sahada herhangi bir ağa kolayca bağlanma.
- **Hızlı IP Yönetimi:** LittleFS üzerinde saklanan son bağlanılan IP ve geçmiş 3 IP hafızası.
- **8 Bağımsız Kanal Yönetimi:** 
  - Gecikme süresi (**DL / Delay**) okuma ve milisaniye bazında anlık güncelleme.
  - Pals süresi (**PL / Pulse Width**) okuma ve güncelleme.
  - Tetikleme kaynağı (**RS / Trigger Input**) seçimi (IP1-IP8, OP1-OP8 / dahili döngü).
  - Kanal bazlı manuel tetikleme (**MP / Manual Pulse**) testi.
- **Genel Ayarlar (kanal listesinin en başında):**
  - Enkoder modu yapılandırması (**RE0**: Kapalı, **RE1**: Tek Faz, **RE2**: Quadrature).
  - Dahili tetik periyodu (**RB1**) okuma ve değiştirme, `0` girilirse kapatma.
  - Canlı enkoder sayacı ekranı (**VL / EN** komutu ile anlık pals sayımı takibi).
- **Bayrak Yönetimi:** Kanal detayında I, O, G, E, F, R, P bayrakları yan yana gösterilir (aktif olanın arka planı dolu). `D` tuşu ile bayraklar açılıp kapatılarak `RS` + `AW` ile kaydedilebilir.
- **Endüstriyel Güvenilirlik:** Yapılan her parametre değişikliğinden sonra kalıcı hafızaya otomatik yazma (**AW / Apply & Write**).
- **Hafif ve Ergonomik Arayüz:** 1.3" I2C OLED ekran üzerinde optimize edilmiş menü tasarımı ve donanımsal sekmesiz (debounced) 4x4 tuş takımı.

---

## 🛠️ Donanım Bileşenleri

| Parça | Model / Açıklama |
|---|---|
| **Mikrodenetleyici** | ESP8266 (NodeMCU / WeMos D1 Mini) |
| **Ekran** | 1.3" I2C SH1106 OLED (128x64) |
| **Tuş Takımı** | 4x4 Matris Membran Keypad |
| **I/O Genişletici** | PCF8574 I2C Expander Modülü (`0x20`) |
| **Hedef Cihaz** | Gardasoft CC320 Timing Controller (TCP Port 30313 / HTTP Port 80) |

---

## 🔌 Bağlantı Şeması (I2C Pinout)

ESP8266 üzerindeki standart I2C hattı hem ekran hem de tuş takımı genişletici tarafından ortak kullanılır:

| ESP8266 Pin | SH1106 OLED | PCF8574 (Keypad) | Açıklama |
|---|---|---|---|
| **3V3 / 5V** | VCC | VCC | Güç Beslemesi |
| **GND** | GND | GND | Toprak Hattı |
| **D2 (GPIO4)** | SDA | SDA | Ortak I2C Veri |
| **D1 (GPIO5)** | SCL | SCL | Ortak I2C Saat |

> **Not:** PCF8574 adres jumper'ları (A0, A1, A2) varsayılan olarak `0x20` adresine ayarlıdır.

---

## ⌨️ Tuş Takımı Haritası

```
 [ 1 ]   [ 2 ] ▲   [ 3 ]     [ A ] (DL / Gecikme)
 [ 4 ]   [ 5 ]     [ 6 ]     [ B ] (PL / Pals Genişliği)
 [ 7 ]   [ 8 ] ▼   [ 9 ]     [ C ] (Trigger / Tetik Kaynağı)
 [ * ]   [ 0 ]     [ # ]     [ D ] (Bayraklar / Flags)
(Geri)  (Test)    (Seç/OK)
```

- **Menüde:** `2` (Yukarı), `8` (Aşağı), `#` (Seç), `*` (Geri / İptal)
- **Kanal Listesi:** İlk satır **GENEL AYARLAR** (enkoder, dahili tetik periyodu, enkoder sayacı), altında CH1-CH8.
- **Kanal Detay Ekranında Kısayollar:**
  - `A`: Gecikme Süresini Değiştir (`DL`)
  - `B`: Pals Genişliğini Değiştir (`PL`)
  - `C`: Tetikleme Kaynağını Değiştir (`RS`)
  - `D`: Bayrakları Düzenle (`I, O, G, E, F, R, P`)
  - `0`: Manuel Tetikleme Testi Gönder (`MP`)

---

## 📦 Gerekli Arduino Kütüphaneleri

Projeyi derlemek için Arduino IDE Kütüphane Yöneticisi üzerinden aşağıdaki kütüphanelerin kurulu olması gerekir:

1. **ESP8266WiFi** (ESP8266 Çekirdeği ile birlikte gelir)
2. **WiFiManager** *(tzapu)*
3. **U8g2** *(oliver)* - OLED ekran sürücüsü
4. **ArduinoJson** *(Benoît Blanchon)* - v6.x
5. **LittleFS** (ESP8266 Çekirdeği dahili)
6. **Wire** (Dahili I2C)

---

## ⚙️ Kurulum & İlk Kullanım

1. Depoyu klonlayın veya indirin.
2. `espd1mini.ino` dosyasını Arduino IDE ile açın.
3. Kart yöneticisinden **LOLIN(WEMOS) D1 R2 & mini** veya **NodeMCU 1.0 (ESP-12E Module)** seçin.
4. Kodu cihaza yükleyin.
5. Cihaz açıldığında daha önce kayıtlı bir Wi-Fi ağı bulamazsa ekranda `GARDASOFT_AP` portalı açılacaktır:
   - Telefonunuzdan veya bilgisayarınızdan `GARDASOFT_AP` Wi-Fi ağına bağlanın.
   - Tarayıcınızda otomatik açılan ekrandan (veya `192.168.4.1`) fabrikanızdaki / yerel ağınızdaki Wi-Fi adını ve şifresini girip kaydedin.
6. Cihaz yerel ağa bağlandıktan sonra OLED ekranından Gardasoft CC320 IP adresini seçin veya girin. Bağlantı sağlandığında tüm kanal bilgileri otomatik çekilecektir.

---

## 📄 Lisans

Bu proje [MIT Lisansı](LICENSE) kapsamında açık kaynak olarak paylaşılmıştır.
