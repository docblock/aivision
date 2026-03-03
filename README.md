Anleitung zum clonen auf einen anderen Rechner
1. Installiere vscode
2. Installiere in vscode die espressif idf Erweiterung
3. Clone den camvx code:
   git clone --recursive docblock/camvx
4. Öffne vscode und in vscode den geclonten Ordner
5. Setze den Zielchip in einem idf-Terminal: idf.py set-target esp32p4
6. In menuconfig ändere die Wifi-Einstellungen auf lokale Gegebenheiten
7. Erstellen Sie das Projekt

   
