# LYWSD02 clock sync gateway — M5StickC Plus / Plus2

Firmware autonome pour resynchroniser des horloges **Xiaomi Mijia LYWSD02** via le BLE
du M5StickC Plus / Plus2, d'après le protocole de <https://saso5.github.io/LYWSD02-clock-sync/>.

## Ce que fait le firmware

- Au boot : Wi-Fi + SNTP (fuseau réglable dans le portail, défaut Europe/Paris), puis synchro de toutes les horloges configurées.
- Synchro automatique : heures configurables dans la page web (liste `HH:MM` séparée par des virgules, défaut **03:00**, heure locale) et **jours de la semaine** (cases Lun→Dim, tous cochés par défaut), totalement autonome.
- **Deep sleep optionnel** (case « Deep sleep between scheduled syncs ») : le stick dort entre deux créneaux, se réveille par timer RTC, fait SNTP + la synchro planifiée, publie le statut MQTT puis se rendort. En mode réveil timer : pas d'allumage d'écran, pas de jingle. Le prochain créneau est recalculé après SNTP à partir des jours + heures cochés (pas de `mktime`, IRAM contrainte). En deep sleep : pas de page web ni de commande MQTT en direct (seulement pendant les fenêtres d'éveil) ; réveil manuel par le bouton alimentation (Plus2, GPIO35). Une fenêtre de 5 min reste éveillée après un boot hors timer (reset / bouton).
- Bouton **A** : synchro manuelle ; l'écran s'allume, affiche la progression (« Manual synchronization in progress », OK/KO + RSSI par horloge) puis « Synchronization complete » avec **jingle item-get Zelda** (buzzer du Plus2 uniquement), puis l'écran s'éteint après 15 s.
- Synchro déclenchée par **MQTT** ou par le bouton **Sync now** de la page web : même séquence, avec « Synchronization via MQTT in progress » / « Web synchronization in progress » ; l'écran s'allume et s'éteint tout seul.
- Fin de synchro : **son positif** (jingle Zelda) si toutes les horloges OK ; **son négatif** (descente grave) si au moins une a échoué (écran « Synchronization failed » ou « Synchronization partial X/Y »), ou si aucune horloge n'est configurée (« No clocks configured »).
- Bouton **B** (appui court) : rallume l'écran. **B** maintenu ≥ 3 s : redémarre en **portail de configuration**.
- Écran de statut : la ligne de chaque horloge passe en **vert** si la synchro a réussi, en **rouge** si elle a échoué (blanc tant qu'aucun résultat).
- Maintien de **A au boot** : portail de configuration.
- Écran M5 (interface en anglais) : IP, heure, résultat par horloge (OK/KO + RSSI + heure de synchro), état MQTT. Au-delà de 5 horloges, l'écran pagine automatiquement (5 par page, 4 s par page). Extinction auto après 15 s sans activité (rallumage par bouton A/B ou événement MQTT).
- **MQTT** optionnel (désactivé si host vide) : voir la section MQTT ci-dessous.
- Page web : bouton **Sync now** (déclenche une synchro de toutes les horloges, uniquement en mode normal ; réponse 409 en mode portail / synchro en cours / aucune horloge), champ **Auto sync times**, cases **Auto sync days** et **Deep sleep between scheduled syncs**.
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
{"zone":"salon","fw":"1.9.0","ip":"192.168.x.x","uptime_s":3600,"now":1766520000,"clocks":[{"label":"Salon","mac":"aa:bb:cc:dd:ee:ff","ok":true,"rssi":-62,"last":1766520000}]}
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
- Build vérifié (23/12 20:56), firmware v1.9.1 :
  - Plus (`m5stick-c`) : SUCCESS, RAM 19.6 % (64 224/327 680), Flash 47.0 % (1 479 807/3 145 728).
  - Plus2 (`m5stickc-plus2`) : SUCCESS, RAM 19.6 % (64 224/327 680), Flash 47.1 % (1 480 415/3 145 728).
  - v1.9.0 : `strftime()` retiré (formatage manuel `%Y-%m-%d %H:%M:%S` / `%H:%M:%S` / `%H:%M` par `snprintf`) pour libérer ~2,8 Ko d'IRAM et faire tenir le deep sleep ESP-IDF ; calcul des créneaux sans `mktime()`. v1.9.1 : lignes horloge vertes/rouges sur l'écran.
- Binaires prêts :
  - Plus : `dist/firmware.bin` (1 511 168 o) et `dist/firmware.factory.bin` (1 576 704 o).
  - Plus2 : `dist/plus2/firmware.bin` (1 511 856 o) et `dist/plus2/firmware.factory.bin` (1 577 392 o).
  - **Premier flash** : le `.factory.bin` (fusionné bootloader+partitions+app) à l'offset **0x0**. ⚠️ Il écrit 0xFF sur la zone NVS (0x9000) → **la configuration est effacée**.
  - **Mise à jour** d'un stick déjà configuré : flasher `firmware.bin` seul à l'offset **0x10000** (`esptool.py write_flash 0x10000 firmware.bin`) → bootloader, table de partitions et **NVS conservés**.
- Flasher via un autre PC : `esptool.py --chip esp32 --baud 460800 write_flash 0x0 firmware.factory.bin` pour la première installation (ou `pio run -t upload` depuis la Raspberry, qui utilise le 0x10000 et préserve la NVS).
- SHA256 Plus : `firmware.bin` = `c508edac727f616fddabdf63938cb4d99109448b228cc49f63f21ca6166422cf` ; `firmware.factory.bin` = `3e27c70f67bf20ed42e6fb71a0a085fd02bd7659d7c1a9ae89656a2736d86e9d`.
- SHA256 Plus2 : `firmware.bin` = `f995d859cf68e17ed77901ae8b1182c0056add59ca1a53b1a52470a40753b623` ; `firmware.factory.bin` = `b8ec874cb5690962197e810680a0eaceb092f9a5408a2b98edd332014aa1c74e`.

## Notes terrain

- Une seule connexion BLE par horloge à la fois (ne pas laisser une autre app/box tenir la connexion).
- Portée : un stick par zone ; le scanner du portail donne le RSSI réel avant de valider l'emplacement.
- Hors deep sleep : alimenter en USB en continu (la batterie interne 120 mAh ne tient pas 24 h). En deep sleep, une 18650 (HAT 18650C) devient utile.
- Deep sleep testé le 23/12 20:36-20:41 sur le Plus2 (créneaux 20:36/20:39, sleep activé) : sleep 130 s → réveil à l'heure, synchro silencieuse, prochain réveil calculé à 86 159 s (≈ 24 h). Config restaurée ensuite (03:00, tous les jours, sleep désactivé). Courant de veille réel non mesuré.
- En deep sleep (Plus2), le réveil manuel se fait par le bouton alimentation (GPIO35). Sur le Plus (AXP192), le timer fonctionne mais le bouton n'est pas armé comme source de réveil par M5Unified.
- Si le Wi-Fi échoue au boot, le stick bascule automatiquement sur le portail de configuration.
- Identifiant de build : voir `firmware.bin` généré et le champ `fw` du statut MQTT.
