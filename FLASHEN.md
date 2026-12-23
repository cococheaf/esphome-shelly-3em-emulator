# Shelly Pro 3EM Emulator: ESP32 einrichten und aktualisieren

Die Weboberfläche läuft auf dem ESP32-WROOM-32 DevKit selbst. Sie wird beim Kompilieren automatisch verpackt und zusammen mit der Firmware aktualisiert. Der ESP braucht keinen weiteren Webserver.

## Bestehendes Gerät aktualisieren

1. Im **ESPHome Device Builder** die eigene YAML sichern. Gerätename, WLAN, feste Adresse, API-Schlüssel, OTA-Zugang und Zuordnung der eigenen Messwerte beibehalten. Die bisherige Komponenten-Version notieren. Bei einem Verweis auf `@main` für die Sicherung den passenden alten Tag einsetzen.
2. Unter `substitutions` den Wert von `component_source` auf `github://cococheaf/esphome-shelly-3em-emulator@v1.2.1` setzen. Steht die Quelle direkt unter `external_components`, dort stattdessen `source` anpassen. Bei festem Tag passt `refresh: never`. Unter `mqtt:` die Einstellung `topic_prefix: null` aus dem Beispiel übernehmen. Der vom Pairing gespeicherte Shelly-Präfix bleibt erhalten.
3. Optional den Frequenzsensor in Hz und `frequency: grid_frequency` sowie die Taste **Shelly Pairing beenden** aus dem [Beispiel](shelly-pro-3em-esp32.yaml) ergänzen. Das Vorzeichen des bereits invertierten Gesamtwerts nicht nochmals drehen.
4. **Validieren → Installieren → Drahtlos**. Beim Neustart pausiert die Datenübertragung kurz. **Kein Reset, kein neues Pairing.** Nach dem Start die Seite des ESP neu laden und die Angaben unter *Kontrolle* vergleichen.

Für spätere ESPHome-Updates bleibt die YAML im Device Builder. Die ESPHome-App aktualisieren und die Firmware des Knotens wieder drahtlos installieren. Der angeheftete Tag bleibt dabei gleich. Nur für eine neue Emulator-Version den Tag ändern. Falls ein späterer Compiler die Konfiguration nicht akzeptiert, vor dem Upload abbrechen. Die bisherige Firmware läuft dann weiter.

Für eine Rückkehr zur vorherigen Version die gesicherte YAML mit dem alten Tag wiederherstellen, validieren und drahtlos installieren. Wurde die Brokerkonfiguration bewusst zurückgesetzt, stellt die alte YAML diese nicht wieder her.

## Erstinstallation

1. Die [YAML](shelly-pro-3em-esp32.yaml) im Device Builder anlegen, die HA-Sensoren und Einheiten prüfen und die [Secrets](secrets.yaml.example) lokal ergänzen. Die öffentliche Vorlage nutzt DHCP. Private Adressen nur in die eigene Kopie eintragen.
2. **Validieren → Installieren**. Für den ersten Flash das DevKit per USB-Datenkabel verbinden. Alternativ das Factory-Image mit [ESPHome Web](https://web.esphome.io/) installieren. Ein mit echten Secrets gebautes Image nie veröffentlichen.
3. Das Gerät über die native ESPHome-Integration in HA einbinden. Wenn eine neue Kopplung nötig ist, **Shelly Pairing starten** drücken. Das iPhone mit dem offenen WLAN `ShellyPro3EM-<MAC>` verbinden und die Einrichtung in SunEnergyXT abschließen. Danach das Pairing beenden. Ohne Eingriff schließt das Fenster nach zehn Minuten.

## Optional: Weboberfläche in Home Assistant einbetten

Ergänze im vorhandenen Block `shelly_pro_3em_emu:` diese Zeile und installiere die Firmware erneut:

```yaml
  web_frame_origin: "http://homeassistant.local:8123"
```

Hier gehört die **lokale Adresse von Home Assistant** hinein, mit Port und ohne Dashboard-Pfad. Verwende genau die Adresse, mit der du HA im Browser oder in der App öffnest. Hostname und IP sind nicht austauschbar. Das [Webseiten-Dashboard](https://www.home-assistant.io/dashboards/iframe/) selbst zeigt weiter auf die Adresse des **ESP32**.

Die Freigabe gilt zusätzlich zur eigenen Adresse des ESP32. Der Aktionsschlüssel bleibt erforderlich. Zum Zurücksetzen die Zeile entfernen und per OTA aktualisieren. Über HTTPS oder Nabu Casa kann die HTTP-Seite des ESP32 nicht eingebettet werden. Den ESP32 nicht ins Internet freigeben.

## Kontrolle

- `http://<Geräteadresse>/`: Netzbezug positiv, Einspeisung negativ. Die große Zahl zeigt den Betrag, der Pfeil die Richtung. Der Verlauf zeigt das Vorzeichen. Lücken bedeuten fehlende oder alte Messwerte.
- **Diagnose → MQTT-Verkehr**: Die letzten zehn Einträge werden im RAM gehalten. Aufklappen pausiert die Anzeige. RX ist Empfang, TX ist lokal eingereiht. Die App muss den Empfang selbst bestätigen. Bei deaktivierten Status-Topics kann der Statuszähler trotz laufender Benachrichtigungen null sein.
- **Gerät**: Der Aktionsschlüssel steht im Device Builder unter **Secrets** als `emulator_action_key` (20–96 zufällige Zeichen). Nicht den API-Schlüssel oder das OTA-Passwort eingeben. Ein Neustart behält die Kopplung; ein MQTT-Reset löscht sie und öffnet das Pairing.
- Die Weboberfläche, die Shelly-Lesezugriffe und MQTT sind nicht verschlüsselt. Nur in einem vertrauenswürdigen Netz betreiben. Bei einem bestehenden Gerät die Umstellung des OTA-Verfahrens getrennt nach der [ESPHome-Anleitung](https://esphome.io/components/ota/esphome/) durchführen.
