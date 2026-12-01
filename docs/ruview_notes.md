# 1. Pierwsze podejście do RuView

Używane repo: https://github.com/ruvnet/RuView/tree/main/firmware/esp32-csi-node

Nasz chip: ESP32-D0WD-V3 (revision v3.1)
Niby niekompatybilny ale patrzymy co da sie zrobic

FLash Size defaultowo jest pod 8MB ale sa przygotowane csv z partycjami pod mniejsze flash size

Przy tych zmianach udało się sflashować kod na naszą ESP


W menuconfigu ustawia się SSID i hasło do łączenia się z siecią

Dobra po zrobieniu AP na osobnej ESP-32

Werdykt: nasza esp jest za słaba do obsługi FW ruview

