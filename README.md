# LYWSD02 clock sync gateway — M5StickC Plus / Plus2

Firmware autonome pour resynchroniser des horloges **Xiaomi Mijia LYWSD02** via le BLE
du M5StickC Plus / Plus2, d'après le protocole de <https://saso5.github.io/LYWSD02-clock-sync/>.

## Ce que fait le firmware

- Au boot : Wi-Fi + SNTP (fuseau réglable dans le portail, défaut Europe/Paris), puis synchro de toutes les horloges configurées.
- Synchro automatique quotidienne : heures configurables dans la page web (liste `HH:MM` séparée par des virgules, défaut **03:00**, heure locale), déclenchée tant que le stick est alimenté — totalement autonome.
- Bouton **A** : synchro manuelle ; l'écran s'allume, affiche la progression (« Manual synchronization in progress », OK/KO + RSSI par horloge) puis « Synchronization complete » avec **jingle item-get Zelda** (buzzer du Plus2 uniquement), puis l'écran s'éteint après 15 s.
- Synchro déclenchée par **MQTT** ou par le bouton **Sync now** de la page web : même séquence, avec « Synchronization via MQTT in progress » / « Web synchronization in progress » ; l'écran s'allume et s'éteint tout seul.
- Fin de synchro : **son positif** (jingle Zelda) si toutes les horloges OK ; **son négatif** (descente grave) si au moins une a échoué (écran « Synchronization failed » ou « Synchronization partial X/Y »), ou si aucune horloge n'est configurée (« No clocks configured »).
- Bouton **B** (appui court) : rallume l'écran. **B** maintenu ≥ 3 s : redémarre en **portail de configuration**.
- Maintien de **A au boot** : portail de configuration.
- Écran M5 (interface en anglais) : IP, heure, résultat par horloge (OK/KO + RSSI + heure de synchro), état MQTT. Au-delà de 5 horloges, l'écran pagine automatiquement (5 par page, 4 s par page). Extinction auto après 15 s sans activité (rallumage par bouton A/B ou événement MQTT).
- **MQTT** optionnel (désactivé si host vide) : voir la section MQTT ci-dessous.
- Page web : bouton **Sync now** (déclenche une synchro de toutes les horloges, uniquement en mode normal ; réponse 409 en mode portail / synchro en cours / aucune horloge), champ **Auto sync times**.
- 10 horloges max par stick ; scan BLE 30 s max par horloge avec **arrêt anticipé** dès qu'elle est vue ; retry ×3 par horloge.

## Protocole BLE (référence)

| Élément | UUID / valeur |
|---|---|
| Service | `ebe0ccb0-7a0a-4b0c-8a1a-6ff2997da3a6` |
| Caractéristique temps | `ebe0ccb7-7a0a-4b0c-8a1a-6ff2997da3a6` |
| Écriture temps | 5 octets : `uint32 LE` epoch UTC (+1800 s si « +30 min ») + `int8` fuseau (ex. +1 hiver / +2 été) |
| Caractéristique unité | `ebe0ccbe-7a0a-4b0c-8a1a-6ff2997da3a6` |
| Écriture unité | 1 octet : 0 = °C, 1 = °F |

Le fuseau est choisi dans le portail (liste de fuseaux horaires POSIX, gère l'heure d'été/hiver) ; l'offset envoyé à chaque synchro est recalculé à partir de l'heure locale.
Le « +30 min » est réglable par horloge (case à cocher dans le portail).

## Configuration (NVS)

1. Premier boot (ou maintien de A au boot, ou B 3 s) → point d'accès `LYWSD02-XXXX` (sans mot de passe), ouvrir **http://192.168.4.1**.
2. Renseigner : Wi-Fi SSID/mot de passe, zone (ex. `salon`), fuseau horaire (liste déroulante), MQTT (base topic — défaut `lywsd02` —, host/port/user/pass). Les topics sont `<base>/<zone>/status` et `<base>/<zone>/sync` (zone slugifiée en minuscules, ex. `lywsd02/home/status`).
3. Bouton **Rechercher les horloges (30 s)** : le scan BLE ajoute automatiquement les appareils dont le nom contient `LYWSD02` (nom = `LYWSD02 <4 derniers octets de la MAC>`, MAC pré-remplie). Un appareil non détecté peut être ajouté à la main (section « Ajouter une horloge manuellement ») ; chaque horloge a nom + MAC + « +30 min » + unité, avec bouton « Retirer ». La liste brute des appareils BLE vus est consultable dans la section repliée.
4. Enregistrer → redémarrage automatique. Le portail s'arrête seul au bout de 5 min.

Les mots de passe vides laissent la valeur existante inchangée. Tout est stocké en NVS (pas de secret dans le code).

En fonctionnement normal (Wi-Fi connecté), la **même page de configuration est aussi servie sur l'IP LAN du stick** (`http://<ip>/`) — pas besoin de repasser par le portail pour changer un paramètre ; « Save and restart » redémarre le stick. Le mode portail (B 3 s / A au boot) reste disponible et sert la page sur `http://192.168.4.1` via l'AP `LYWSD02-XXXX`.

## MQTT

Exemple de statut :

~~~json
{"zone":"salon","fw":"1.8.1","ip":"192.168.x.x","uptime_s":3600,"now":1766520000,"clocks":[{"label":"Salon","mac":"aa:bb:cc:dd:ee:ff","ok":true,"rssi":-62,"last":1766520000}]}
~~~

### Commandes MQTT disponibles

| Topic | Sens | Payload | Effet |
|---|---|---|---|
| `<base>/<zone>/status` (défaut `lywsd02/<zone>/status`) | stick → broker (retained) | JSON | Publié après chaque synchro et à la connexion MQTT : `{"zone","fw","ip","uptime_s","now","clocks":[{"label","mac","ok","rssi","last"}]}` |
| `<base>/<zone>/sync` | broker → stick | `all` (ou vide, `1`, `sync`) | Synchro de **toutes** les horloges |
| `<base>/<zone>/sync` | broker → stick | nom d'une horloge (insensible à la casse) ou sa MAC | Synchro de **cette** horloge uniquement |

Exemples :

~~~bash
mosquitto_pub -h <broker> -t lywsd02/salon/sync -m all
mosquitto_pub -h <broker> -t lywsd02/salon/sync -m "Clock 1"
mosquitto_pub -h <broker> -t lywsd02/salon/sync -m "aa:bb:cc:dd:ee:ff"
mosquitto_sub -h <broker> -t lywsd02/salon/status -v
~~~

Toute synchro MQTT allume l'écran, affiche la progression, puis le son de fin (positif ou négatif) et l'écran s'éteint après 15 s.

## Compiler / flasher

~~~bash
cd lywsd02-clock-sync
pio run                        # M5StickC Plus (défaut)
pio run -e m5stickc-plus2      # M5StickC Plus2
pio run -e m5stickc-plus2 -t upload   # stick branché en USB-C
~~~

- **M5StickC Plus2** : SoC ESP32-PICO-V3-02, 8 Mo flash + 2 Mo PSRAM, écran 135×240 ST7789V2, boutons A/B + bouton alim, IMU MPU6886, micro/buzzer/RTC BM8563, **pas d'AXP192** (alim différente). Variante board locale `boards/m5stickc-plus2.json` (`m5stack_stickc_plus2`, `-DARDUINO_M5STICK_C_PLUS2`) et `fallback_board = board_M5StickCPlus2` forcé dans `setup()` (M5Unified 0.3.1 ne détecte pas toujours la carte). Le firmware n'utilise ni IMU, ni micro, ni PSRAM ; le buzzer du Plus2 est piloté directement en LEDC (GPIO2).
- Plateforme : pioarduino `55.03.312` (Arduino 3.3.12 / ESP-IDF 5.5), board locale `boards/m5stickc-plus.json` (variante `m5stack_stickc_plus`, `-DARDUINO_M5STICK_C_PLUS` ; le board `m5stick-c` pointe vers un variant supprimé), partition `huge_app.csv` (3 Mo app, pas d'OTA).
- Libs épinglées : M5GFX 0.3.1, NimBLE-Arduino 2.6.1, ArduinoJson 7.4.3, PubSubClient 2.8. **M5Unified 0.3.1 est vendoré dans `lib/M5Unified`** avec l'appel `M5.Rtc.setSystemTimeFromRtc()` commenté : cela retire la référence `mktime()` (897 o d'IRAM) qui faisait déborder `iram0_0_seg` de 360 o (SNTP fait foi pour l'heure).
- Build vérifié (23/12 13:41), firmware v1.8.1 :
  - Plus (`m5stick-c`) : SUCCESS, RAM 19.9 % (65 128/327 680), Flash 47.1 % (1 480 971/3 145 728).
  - Plus2 (`m5stickc-plus2`) : SUCCESS, RAM 19.9 % (65 128/327 680), Flash 47.1 % (1 481 687/3 145 728).
- Binaires prêts :
  - Plus : `dist/firmware.bin` (1 511 920 o) et `dist/firmware.factory.bin` (1 577 456 o).
  - Plus2 : `dist/plus2/firmware.bin` (1 512 720 o) et `dist/plus2/firmware.factory.bin` (1 578 256 o).
  - **Premier flash** : le `.factory.bin` (fusionné bootloader+partitions+app) à l'offset **0x0**. ⚠️ Il écrit 0xFF sur la zone NVS (0x9000) → **la configuration est effacée**.
  - **Mise à jour** d'un stick déjà configuré : flasher `firmware.bin` seul à l'offset **0x10000** (`esptool.py write_flash 0x10000 firmware.bin`) → bootloader, table de partitions et **NVS conservés**.
- Flasher via un autre PC : `esptool.py --chip esp32 --baud 460800 write_flash 0x0 firmware.factory.bin` pour la première installation (ou `pio run -t upload` depuis la Raspberry, qui utilise le 0x10000 et préserve la NVS).
- SHA256 Plus : `firmware.bin` = `76b321b8853cd83fa76ea18ef55af050fc347e65b4d00ffb5388ee14666c92b8` ; `firmware.factory.bin` = `24f322beb575e4a0798154c76ed9e102d62a5e45f53e142afbd330c5d59415ff`.
- SHA256 Plus2 : `firmware.bin` = `c6f2951f5d19b262feddc4839ee12728f82d4addd49e7271f3b580f5a9fd51d5` ; `firmware.factory.bin` = `96090dda865e4b01fb4f81dee4594cf03ec40c4eba64b681e42cfaee97f65a05`.

## Notes terrain

- Une seule connexion BLE par horloge à la fois (ne pas laisser une autre app/box tenir la connexion).
- Portée : un stick par zone ; le scanner du portail donne le RSSI réel avant de valider l'emplacement.
- Alimenter en USB en continu (la batterie 120 mAh ne tient pas 24 h).
- Si le Wi-Fi échoue au boot, le stick bascule automatiquement sur le portail de configuration.
- Identifiant de build : voir `firmware.bin` généré et le champ `fw` du statut MQTT.
