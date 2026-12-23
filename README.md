# LYWSD02 clock sync gateway — M5StickC Plus / Plus2

Firmware autonome pour resynchroniser des horloges **Xiaomi Mijia LYWSD02** via le BLE
du M5StickC Plus / Plus2, d'après le protocole de <https://saso5.github.io/LYWSD02-clock-sync/>.

## Ce que fait le firmware

- Au boot : Wi-Fi + SNTP (fuseau réglable dans le portail, défaut Europe/Paris), puis synchro de toutes les horloges configurées.
- Synchro automatique : heures configurables dans la page web (liste `HH:MM` séparée par des virgules, défaut **03:00**, heure locale) et **jours de la semaine** (cases Lun→Dim, tous cochés par défaut), totalement autonome.
- **Deep sleep optionnel** (case « Deep sleep between scheduled syncs ») : le stick dort entre deux créneaux, se réveille par timer RTC, fait SNTP + la synchro planifiée, publie le statut MQTT puis se rendort. En mode réveil timer : pas d'allumage d'écran, pas de jingle. Le prochain créneau est recalculé après SNTP à partir des jours + heures cochés (pas de `mktime`, IRAM contrainte). En deep sleep : pas de page web ni de commande MQTT en direct (seulement pendant les fenêtres d'éveil) ; réveil manuel par le bouton alimentation (Plus2, GPIO35). Une fenêtre de **10 min** reste éveillée après un boot hors timer (reset / bouton) ; chaque appui A/B la prolonge de 10 min.
- **Auto-découverte** (case « Auto-discover all LYWSD02 before each sync », désactivée par défaut) : avant chaque synchro complète (boot, créneau, bouton A, MQTT `all`), un scan BLE global de 30 s collecte tous les LYWSD02 qui s'annoncent, ajoute les nouveaux à la config (nom + MAC, unité « do not change ») et **sauvegarde la NVS** ; les horloges configurées mais absentes du scan passent KO « not found (scan) ». Les 10 horloges max restent la limite. Effet de bord : une horloge retirée de la liste revient au prochain scan, et une horloge d'un voisin à portée serait ajoutée.
- Bouton **A** : synchro manuelle ; l'écran s'allume, affiche la progression (« Manual synchronization in progress », OK/KO + RSSI par horloge) puis « Synchronization complete » avec **jingle item-get Zelda** (buzzer du Plus2 uniquement), puis l'écran s'éteint après 15 s.
- Synchro déclenchée par **MQTT** ou par le bouton **Sync now** de la page web : même séquence, avec « Synchronization via MQTT in progress » / « Web synchronization in progress » ; l'écran s'allume et s'éteint tout seul.
- Fin de synchro : **son positif** (jingle Zelda) si toutes les horloges OK ; **son négatif** (descente grave) si au moins une a échoué (écran « Synchronization failed » ou « Synchronization partial X/Y »), ou si aucune horloge n'est configurée (« No clocks configured »).
- Bouton **B** (appui court) : rallume l'écran. **B** maintenu ≥ 3 s : redémarre en **portail de configuration**.
- Écran de statut : la ligne de chaque horloge passe en **vert** si la synchro a réussi, en **rouge** si elle a échoué (blanc tant qu'aucun résultat).
- Maintien de **A au boot** : portail de configuration.
- Écran M5 (interface en anglais) : IP, heure, résultat par horloge (OK/KO + RSSI + heure de synchro), état MQTT. Au-delà de 5 horloges, l'écran pagine automatiquement (5 par page, 4 s par page). Extinction auto après 15 s sans activité (rallumage par bouton A/B ou événement MQTT).
- **MQTT** optionnel (désactivé si host vide) : voir la section MQTT ci-dessous.
- Page web : bouton **Sync now** (déclenche une synchro de toutes les horloges, uniquement en mode normal ; réponse 409 en mode portail / synchro en cours / aucune horloge), champ **Auto sync times**, cases **Auto sync days**, **Deep sleep between scheduled syncs** et **Auto-discover all LYWSD02 before each sync**, version du firmware affichée, protection OTA optionnelle.
- `GET /status` : état JSON instantané (fw, now, sleep, autodisc, mqtt, sync_busy, `clocks[]` avec label/mac/ok/rssi/last/error). Utile pour vérifier sans écran ni série.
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
{"zone":"salon","fw":"1.11.3","ip":"192.168.x.x","uptime_s":3600,"now":1766520000,"clocks":[{"label":"Salon","mac":"aa:bb:cc:dd:ee:ff","ok":true,"rssi":-62,"last":1766520000}]}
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
- Plateforme : pioarduino `55.03.312` (Arduino 3.3.12 / ESP-IDF 5.5), board locale `boards/m5stickc-plus.json` (variante `m5stack_stickc_plus`, `-DARDUINO_M5STICK_C_PLUS` ; le board `m5stick-c` pointe vers un variant supprimé). Tables de partitions OTA locales : `partitions/ota-4m.csv` (Plus : app0/app1 de 0x1C0000) et `partitions/ota-8m.csv` (Plus2 : app0/app1 de 0x300000), NVS 0x9000/0x5000 et otadata 0xe000/0x2000 inchangés.
- Libs épinglées : M5GFX 0.3.1, NimBLE-Arduino 2.6.1, ArduinoJson 7.4.3, PubSubClient 2.8. **M5Unified 0.3.1 est vendoré dans `lib/M5Unified`** avec l'appel `M5.Rtc.setSystemTimeFromRtc()` commenté : cela retire la référence `mktime()` (897 o d'IRAM) qui faisait déborder `iram0_0_seg` de 360 o (SNTP fait foi pour l'heure).
- Build vérifié (23/12 22:15), firmware v1.11.3 :
  - Plus (`m5stick-c`) : SUCCESS, RAM 19.7 % (64 568/327 680), Flash 81.3 % de l'app0 (1 492 751/1 835 008).
  - Plus2 (`m5stickc-plus2`) : SUCCESS, RAM 19.7 % (64 568/327 680), Flash 47.5 % de l'app0 (1 493 515/3 145 728).
  - v1.9.0 : `strftime()` retiré (formatage manuel par `snprintf`) pour libérer ~2,8 Ko d'IRAM ; deep sleep ESP-IDF. v1.9.1 : lignes horloge vertes/rouges. v1.10.0 : OTA HTTP + partitions OTA. v1.11.0 : auto-découverte LYWSD02, OTA sans mot de passe (protection optionnelle). v1.11.1 : attente de libération du client BLE entre deux horloges + garde `createClient()` nullptr (corrige un crash en auto-découverte). v1.11.2 : fenêtre d'éveil 10 min après réveil bouton/reset. v1.11.3 : endpoint `GET /status` (JSON état des horloges).
- Binaires prêts :
  - Plus : `dist/firmware.bin` (1 525 104 o), `dist/firmware.factory.bin` (1 590 640 o), `dist/partitions.bin` (3 072 o).
  - Plus2 : `dist/plus2/firmware.bin` (1 525 952 o), `dist/plus2/firmware.factory.bin` (1 591 488 o), `dist/plus2/partitions.bin` (3 072 o).
  - **Premier flash (ou reset usine)** : le `.factory.bin` (fusionné bootloader + table OTA + app) à l'offset **0x0**. ⚠️ Il écrit 0xFF sur la NVS (0x9000) → configuration effacée.
  - **Mise à jour 1.9.x → 1.10.0** (NVS conservée) : `write_flash 0x8000 partitions.bin 0x10000 firmware.bin` puis `erase_region 0xe000 0x2000` (otadata). Table de partitions et app remplacées, NVS 0x9000-0xE000 intacte.
  - **Mise à jour 1.10.x** : par HTTP OTA (voir ci-dessous), plus besoin de câble.
  - Sur ce montage USB-série, après `write_flash` le stick peut rester en reset : pulser RTS (ou débrancher/rebrancher) si aucun log n'apparaît.
- Flasher via un autre PC : `esptool.py --chip esp32 --baud 460800 write_flash 0x0 firmware.factory.bin` pour la première installation (ou `pio run -t upload` depuis la Raspberry, qui utilise le 0x10000 et préserve la NVS).
- SHA256 Plus : `firmware.bin` = `220a9d289e77ff8fafa861a492eae881512f01efd613d8204d82751aea99ad8a` ; `firmware.factory.bin` = `abe8064c109f581f4639f8207499191ec261924b3b4eceaab960aabb4ce0a3a2` ; `partitions.bin` = `dd2b067d02ea0db7452f8ade65d8e2717f88246098658bd4342ae355114b6831`.
- SHA256 Plus2 : `firmware.bin` = `70158c3902814cabbf18afa2569c244e895ad5786149823a5a2235b0622bf651` ; `firmware.factory.bin` = `e60baecb2e7b77adcbb07060b29abe499f857cd6d1c36a2a2b303073357edf41` ; `partitions.bin` = `a67752ec6219ff63f32ee2416bfa0005ed34d0e6dba59a36eba21f6c666319c5`.

## HTTP OTA (v1.10.0+)

- **Par défaut** : OTA **ouverte sur le LAN**, sans mot de passe (champ vide). La protection est optionnelle : cocher « Protect HTTP OTA with a password » + renseigner le mot de passe, puis « Save and restart ». Si protégée, un mauvais mot de passe (ou absent) donne **403** ; décocher la case efface le mot de passe.
- **Mettre à jour** : section « Firmware update (HTTP OTA) » de la page (champ mot de passe vide si non protégée + `firmware.bin`), ou :
  ~~~bash
  curl -F "fw=@dist/plus2/firmware.bin" http://<ip>/update                      # OTA ouverte
  curl -F "otapass=MOTDEPASSE" -F "fw=@dist/plus2/firmware.bin" http://<ip>/update  # OTA protégée
  ~~~
  L'ordre des champs multipart compte : `otapass` avant `fw`.
- Le stick écrit dans le slot inactif (`app0`/`app1`), vérifie l'image, redémarre et **conserve la NVS**. Réponse 200 « Firmware updated. Rebooting... » ; 403 mauvais mot de passe (si protégée) ; 400 échec.
- HTTP en clair : à réserver au LAN. En deep sleep, OTA seulement pendant une fenêtre d'éveil.

## Notes terrain

- Une seule connexion BLE par horloge à la fois (ne pas laisser une autre app/box tenir la connexion).
- Portée : un stick par zone ; le scanner du portail donne le RSSI réel avant de valider l'emplacement.
- Hors deep sleep : alimenter en USB en continu (la batterie interne 120 mAh ne tient pas 24 h). En deep sleep, une 18650 (HAT 18650C) devient utile.
- Deep sleep testé le 23/12 20:36-20:41 sur le Plus2 (créneaux 20:36/20:39, sleep activé) : sleep 130 s → réveil à l'heure, synchro silencieuse, prochain réveil calculé à 86 159 s (≈ 24 h). Config restaurée ensuite (03:00, tous les jours, sleep désactivé). Courant de veille réel non mesuré.
- **OTA HTTP testée le 23/12 21:27 sur le Plus2** : upload de `firmware.bin` 1 521 120 o en 12,7 s → HTTP 200 → reboot → `[OTA] written 1521120 bytes, OK` → config rechargée (`zone=Home clocks=4`), NVS conservée, page v1.10.0 ; mauvais mot de passe → 403.
- **Auto-découverte testée le 23/12 21:40-21:51 sur le Plus2** : avec `74D6` retirée de la config, le scan global en a vu 5 et l'a ré-ajoutée + a ajouté l'inconnue `3f:5b:7d:81:1d:1e` (5 horloges en config désormais). La v1.11.0 plantait (`StoreProhibited`, `Unable to create client; already at max: 1`) car `deleteClient()` libère le client de façon asynchrone ; v1.11.1 attend un slot libre (3 s max) et vérifie le nullptr → 5 horloges synchronisées sans crash. ⚠️ L'auto-découverte ré-ajoute toute horloge retirée et ajoute tout LYWSD02 à portée.
- **OTA sans mot de passe testée le 23/12 21:50** (protection désactivée) : `curl -F fw=@...` → 200 en 12,7 s → reboot v1.11.1, config conservée.
- En deep sleep (Plus2), le réveil manuel se fait par le bouton alimentation (GPIO35). Sur le Plus (AXP192), le timer fonctionne mais le bouton n'est pas armé comme source de réveil par M5Unified.
- Si le Wi-Fi échoue au boot, le stick bascule automatiquement sur le portail de configuration.
- Identifiant de build : voir `firmware.bin` généré et le champ `fw` du statut MQTT.
