# Devlog

## 1030

### Początek rozkminiki nad tematem

Zaczęliśmy zastanawiać się jak podejść do danego tematu.

Pierwszym pomysłem był **system monitorowania dobrostanu osób starszych**. Byłby to tani system do użytku domowego skłądający się (w minimalnej wersji z dwóch węzłów), które śledzą zachowanie i położenie osoby w budynku. Wykrywają potencjalnie niebezpieczne sytuacje i mogą wysyłać powiadomienia push do zdefiniowanych osób (np. członków rodziny). Takie rozwiązanie wydaje się uzasadnione w starzejącym się społeczeństwie, gdzie rodziny rzadko mieszakają wielopokoleniowo i potrzebują narzędzi do zdalnego monitorowania stanu osób starszych.

System pozwalałby na śledzenie położenia osoby w budynku i wykrywanie przemieszczania się między pomieszczeniami. Na tej podstawie możnaby definiować powiadomienia. Np. osoba starsza nie wstała z łóżka do 10, co może oznaczać niebezpieczną sytuację -> system wysyła powiadomienie.

### Minimalne założenia

- wykrywanie obecności w pomieszczeniach
- wykrywanie przemieszczania się między pomieszczeniami, logowanie kolejności
- wykrywanie ruchu wewnątrz pomieszczeń
- wysyłanie powiadomień push do zdefiniowanych kontaktów w przypadku braku aktywności osoby monitorowanej, nie pojawienia się w danym pomieszczeniu w określonym czasie, zbyt długie przebywanie w danym pomieszczeniu
- możliwość integracji węzła ruchomego, dla poprawienia dokładności lokalizacji
- dynamiczna rekonfiguracja sieci węzłów (mesh)
- zbadanie możliwości integracji posiadanych urządzeń IoT do sieci (np. smart termostaty)

## 1322

### Health check węzłów

Przetestowano 3 węzły ESP z zastosowaniem biblioteki ESP_CSI. Potwierdzono działanie, odebrano surowe dane CSI ze wszystkich 3 urządzeń. Jeszcze nie wiadomo jak interpretować surowe dane. Rozważamy skorzystanie z projektu RuView (licencja MIT) jako podstawy naszego rozwiązania.

## 1423

### Web app

Rozpoczęto prace nad aplikacją webową z dashboardem zdarzeń systemu. APlikacja jest ukierunkowana na urządzenia mobilne. W wersji propotypowej dostęp tylko przez przeglądarkę z potencjałem na aplikację mobilną. Przewiduje się dwa widoki, dla opiekuna i osoby podopiecznej.

## 1445

### Starting point firmware'u

Skonfigurowano wspólny punkt startu dla firmaware'u węzłów. Firmware powstaje z zastosowaniem ESP-IDF v5.4.2.

## 1643

### mesh na ESP NOW

Osiągnięto dynamiczną konfigurację pomiędzy węzłami będącymi w swoim zasięgu. Jeden z węzłów dynamicznie zostaje koordynatorem, reszta pracownikami. Gdy dotychczasowy koordynator zostanie wyłączony, inny węzeł przejmuje jego rolę.

## 1705

### test wykrywania obecności przy dwóch węzłach

Przeprowadzono test z dwoma węzłami: jeden wystawia AP, drugi łaczy się do niego i bada dane CSI za pomocą zmodyfikowanego kodu RuView. Odebrane dane wyglądają jak szum. Coś jest nie tak.

## 1945

### Zmiana podejścia na czytanie surowego CSI

RuView okazało się za ciężkie na dostępne moduły ESP. Zmieniono podejście na interpretowanie surowych danych CSI na podstawie oficjalnego przykładu. Aktualnie dane przetwarza laptop, dążymy do uniezależnienia działania od komputera i przetwarzania danych w całości na esp32 w dynamicznej sieci. 


## 2130

### Pomyślne uruchomienie 3 modułów ESP z WiFi Sensingiem i meshem

Udało się uruchomić i skalibrować 3 ESP32, które poprawnie wskazywały stan (EMPTY, STILL, MOVING) i po odłączeniu jednej z nich, pomiędzy dwoma pozostałymi odbyła się negocjacja nowego AP. Zaczęto pracę nad dashboardem.

## 2315

### ESP32 RIP

Poszła iskra do ESP32, od tego czasu dziwnie sie zachowuje...

## 0030

### Komunikacja ESP -> dashboard

Pomyślnie przekierowano ramki danych do dashboarda

## 0115

### Drzemka

Drzemka

## 0215

### Wracamy do kodowania

W miedzyczasie udalo sie zrobic dzialanie rekalibracji, próbujemy teraz zmergować WifiSensing + Mesh + Rekalibracje + Udp zeby szlo do dashboard


## 0330

### Merge dotychczasowych featerów

Udało się zmergować wszystkie feature, przechodzimy do flashowania esp i kalibracji

## 0430

### Kalibracja i testy

Rekonfiguracja mesha i kalibracja przechodzi pomyślnie, natomiast otrzymane pomiary przestają robić sens


## 0530

### Omamy

Gdy zamykam oczy widzę falę elektromagnetyczne... esp32 wydają się być samoświadome... zaczynam przechodzić z dziedziny czasu w dziedzinę częstotliwości...

## 0700

### Po drugiej drzemce troche lepiej
