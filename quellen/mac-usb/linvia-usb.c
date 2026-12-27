/* Linvia: gibt einzelne USB-Geraete dieses Computers (Mac oder Linux) an den Linux-Desktop weiter.
 * Spricht das Protokoll usbip (docs.kernel.org/usb/usbip_protocol.html), Gegenstueck ist der Treiber vhci-hcd im Linux-Kern.
 *   linvia-usb --liste               zeigt die Geraete als JSON, ohne besondere Rechte
 *   linvia-usb SOCKEL UID PID        wartet am Unix-Sockel, nur fuer diese Person, bis das Programm PID endet (braucht Verwalterrechte) */
#include <arpa/inet.h>
#include <errno.h>
#include <libusb.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* Fehlernummern des Linux-Kerns, auf dem Mac heissen andere so */
enum { L_ENOENT = 2, L_EPIPE = 32, L_EPROTO = 71, L_EOVERFLOW = 75, L_ECONNRESET = 104, L_ESHUTDOWN = 108, L_ETIMEDOUT = 110, L_EREMOTEIO = 121 };
enum { SUBMIT = 1, UNLINK = 2, RET_SUBMIT = 3, RET_UNLINK = 4, KURZ_FALSCH = 0x0001, NULLPAKET = 0x0040, GROESSTES = 16 * 1024 * 1024 };

struct kopf { uint32_t befehl, nr, devid, richtung, ep, a, b, c, d, e; uint8_t setup[8]; };   /* 48 Byte, alles in Netzreihenfolge */
struct teil { uint32_t versatz, laenge, echt, status; };
struct leitung;
struct auftrag { struct auftrag *naechster; struct leitung *l; struct libusb_transfer *t; uint8_t *puffer; uint32_t nr, flags, abbruch, nachher; int rein, laenge, zustand, paket, schon, mit, nochmals; struct auftrag *kette; };
/* WARTET: noch nicht oder nicht mehr am Geraet. BEENDET: wir selbst brechen ab, vor dem Umstellen. STILL: die Leitung ist zu, niemand wartet auf eine Antwort */
enum { WARTET, LAEUFT, ABBRECHEN, BEENDET, STILL, FERTIG };
/* macOS bricht mit einem Auftrag immer alle am selben Anschluss ab. Die uebrigen sollen davon nichts merken: Sie laufen danach in der gleichen
 * Reihenfolge weiter, und was schon uebertragen ist (schon), zaehlt. Neue warten so lange (mit). Steuerauftraege gehen dort einzeln ans Geraet,
 * dann reisst keiner einen anderen mit, und kein angefangener Befehl laeuft zweimal */
#ifndef ALLE_MIT
#ifdef __APPLE__
#define ALLE_MIT 1
#else
#define ALLE_MIT 0
#endif
#endif
struct leitung {
  int s; _Atomic int tot;
  libusb_device_handle *h;
  struct libusb_config_descriptor *k;
  pthread_mutex_t liste, schreiben;
  pthread_cond_t leer;
  struct auftrag *offen;   /* in der Reihenfolge, in der sie ankamen */
  struct leitung *naechste;
  uint32_t letzter, voraus[16]; unsigned voraus_n;   /* Der Linux-Kern schickt das Abbrechen manchmal vor dem Auftrag, siehe abbrechen() */
};
static libusb_context *usb;
static uid_t person;
static char sockel[108];
static volatile int leitungen;
static pthread_mutex_t aktive_sperre = PTHREAD_MUTEX_INITIALIZER;
static struct leitung *aktive;   /* hier ist gerade ein Geraet offen */

static int lesen(int s, void *p, size_t n) {
  for (char *q = p; n;) { ssize_t r = read(s, q, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; q += r; n -= (size_t)r; }
  return 0;
}
static int schreiben(int s, const void *p, size_t n) {
  for (const char *q = p; n;) { ssize_t r = write(s, q, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; q += r; n -= (size_t)r; }
  return 0;
}
static void busid(libusb_device *d, char *b, size_t n) {   /* wie im Linux-Kern: Bus und Weg ueber die Anschluesse */
  uint8_t p[8]; int z = libusb_get_port_numbers(d, p, 8), o = snprintf(b, n, "%d", libusb_get_bus_number(d));
  for (int i = 0; i < z; i++) o += snprintf(b + o, n - (size_t)o, "%c%d", i ? '.' : '-', p[i]);
  if (z <= 0) snprintf(b + o, n - (size_t)o, "-0.%d", libusb_get_device_address(d));
}
/* Reine Netzwerkanschluesse, zum Beispiel im Dock: gibt man sie weg, reisst die Verbindung zum Desktop ab, ueber die sie laufen.
 * Manche zeigen das nur in einer anderen Konfiguration als der aktiven, darum alle ansehen */
static int netzwerk(libusb_device *d, int anzahl) {
  for (int c = 0; c < anzahl; c++) {
    struct libusb_config_descriptor *k; int netz = 0, anderes = 0;
    if (libusb_get_config_descriptor(d, (uint8_t)c, &k)) continue;
    for (int i = 0; i < k->bNumInterfaces; i++) {
      if (k->interface[i].num_altsetting < 1) continue;
      const struct libusb_interface_descriptor *t = &k->interface[i].altsetting[0]; const int u = t->bInterfaceSubClass;
      if ((t->bInterfaceClass == LIBUSB_CLASS_COMM && (u == 6 || u == 12 || u == 13 || u == 14)) || (t->bInterfaceClass == LIBUSB_CLASS_WIRELESS && u == 1 && t->bInterfaceProtocol == 3)) netz = 1;   /* ECM, EEM, NCM, MBIM, RNDIS */
      else if (t->bInterfaceClass != LIBUSB_CLASS_DATA) anderes = 1;
    }
    libusb_free_config_descriptor(k);
    if (netz && !anderes) return 1;
  }
  return 0;
}
/* 0 = darf mit. Speicher kommt als Ordner mit, Hubs gehen nicht, Maus und Tastatur gehen schon ueber die Verbindung */
static int ungeeignet(libusb_device *d, const struct libusb_device_descriptor *b) {
  struct libusb_config_descriptor *k;
  int eingabe = 0, anderes = 0, speicher = b->bDeviceClass == LIBUSB_CLASS_MASS_STORAGE;
  if (b->bDeviceClass == LIBUSB_CLASS_HUB || (b->idVendor == 0x1d6b && b->idProduct <= 3)) return 1;
  if (netzwerk(d, b->bNumConfigurations)) return 1;
  if (libusb_get_active_config_descriptor(d, &k) && libusb_get_config_descriptor(d, 0, &k)) return 1;
  for (int i = 0; i < k->bNumInterfaces; i++) {
    if (k->interface[i].num_altsetting < 1) continue;
    const struct libusb_interface_descriptor *t = &k->interface[i].altsetting[0];
    if (t->bInterfaceClass == LIBUSB_CLASS_MASS_STORAGE) speicher = 1;
    if (t->bInterfaceClass == LIBUSB_CLASS_HID) { if (t->bInterfaceSubClass == 1 && t->bInterfaceProtocol) eingabe = 1; } else anderes = 1;
  }
  libusb_free_config_descriptor(k);
  return speicher || (eingabe && !anderes && b->idVendor != 0x1050);   /* 1050: YubiKeys melden sich auch als Tastatur */
}
static void text(libusb_device_handle *h, uint8_t i, char *z, size_t n) {
  unsigned char b[128]; size_t o = 0; int l = h && i ? libusb_get_string_descriptor_ascii(h, i, b, sizeof b) : 0;
  for (int j = 0; j < l && o + 1 < n; j++) if (b[j] >= 32 && b[j] < 127 && b[j] != '"' && b[j] != '\\') z[o++] = (char)b[j];
  while (o && z[o - 1] == ' ') o--;
  z[o] = 0;
}
static int liste(void) {
  libusb_device **alle; ssize_t n = libusb_get_device_list(usb, &alle); int erstes = 1;
  printf("{\"Devices\":[");
  for (ssize_t i = 0; i < n; i++) {
    struct libusb_device_descriptor b; char id[40], von[64] = "", was[64] = ""; libusb_device_handle *h = NULL;
    if (libusb_get_device_descriptor(alle[i], &b) || ungeeignet(alle[i], &b)) continue;
    busid(alle[i], id, sizeof id);
    if (!libusb_open(alle[i], &h)) { text(h, b.iManufacturer, von, sizeof von); text(h, b.iProduct, was, sizeof was); libusb_close(h); }
    if (*was && *von && !strncasecmp(was, von, strlen(von))) *von = 0;
    printf("%s{\"BusId\":\"%s\",\"PersistedGuid\":\"\",\"Description\":\"", erstes ? "" : ",", id);
    if (*was || *von) printf("%s%s%s", von, *von && *was ? " " : "", was); else printf("USB-Ger\xc3\xa4t %04x:%04x", b.idVendor, b.idProduct);
    printf("\"}"); erstes = 0;
  }
  printf("]}\n");
  if (n >= 0) libusb_free_device_list(alle, 1);
  return 0;
}

static uint32_t fehler(enum libusb_transfer_status s) {
  switch (s) {
    case LIBUSB_TRANSFER_COMPLETED: return 0;
    case LIBUSB_TRANSFER_STALL: return (uint32_t)-L_EPIPE;
    case LIBUSB_TRANSFER_TIMED_OUT: return (uint32_t)-L_ETIMEDOUT;
    case LIBUSB_TRANSFER_CANCELLED: return (uint32_t)-L_ECONNRESET;
    case LIBUSB_TRANSFER_NO_DEVICE: return (uint32_t)-L_ESHUTDOWN;
    case LIBUSB_TRANSFER_OVERFLOW: return (uint32_t)-L_EOVERFLOW;
    default: return (uint32_t)-L_EPROTO;
  }
}
/* Das Geraet ist nicht mehr da: ausgesteckt, oder es hat sich neu angemeldet, wie iPhones und manche Dongles beim Umschalten. Was offen ist, gilt
 * dann nie mehr. Darum die Leitung schliessen, so merkt es Linvia und holt das Geraet neu, sobald es wieder da ist */
static void verloren(struct leitung *l) { l->tot = 1; shutdown(l->s, SHUT_RDWR); }
static int LIBUSB_CALL ausgesteckt(libusb_context *c, libusb_device *d, libusb_hotplug_event e, void *p) {
  (void)c; (void)e; (void)p;
  pthread_mutex_lock(&aktive_sperre);
  for (struct leitung *l = aktive; l; l = l->naechste) if (libusb_get_device(l->h) == d) verloren(l);
  pthread_mutex_unlock(&aktive_sperre);
  return 0;
}
static void antworten(struct leitung *l, uint32_t nr, uint32_t status, uint32_t echt, uint32_t pakete, uint32_t falsche, const void *daten, size_t n, const struct teil *t) {
  struct kopf k = {htonl(RET_SUBMIT), htonl(nr), 0, 0, 0, htonl(status), htonl(echt), 0, htonl(pakete), htonl(falsche), {0}};
  pthread_mutex_lock(&l->schreiben);
  if (schreiben(l->s, &k, sizeof k) || (n && schreiben(l->s, daten, n)) || (pakete && schreiben(l->s, t, pakete * sizeof *t))) l->tot = 1;
  pthread_mutex_unlock(&l->schreiben);
}
static void abgebrochen(struct leitung *l, uint32_t nr, uint32_t status) {   /* nr so, wie sie ankam */
  struct kopf r = {htonl(RET_UNLINK), nr, 0, 0, 0, htonl(status), 0, 0, 0, 0, {0}};
  pthread_mutex_lock(&l->schreiben); if (schreiben(l->s, &r, sizeof r)) l->tot = 1; pthread_mutex_unlock(&l->schreiben);
}
static void weg(struct auftrag *a) {   /* aus der Liste nehmen und freigeben */
  struct leitung *l = a->l;
  pthread_mutex_lock(&l->liste);
  if (a->nachher) { pthread_mutex_unlock(&l->liste); abgebrochen(l, a->nachher, 0); pthread_mutex_lock(&l->liste); }
  for (struct auftrag **p = &l->offen; *p; p = &(*p)->naechster) if (*p == a) { *p = a->naechster; break; }
  if (!l->offen) pthread_cond_broadcast(&l->leer);
  pthread_mutex_unlock(&l->liste);
  libusb_free_transfer(a->t); free(a->puffer); free(a);
}
/* Kam trotz Abbruch noch etwas an, darf es nicht verloren gehen: zuerst die Antwort mit den Daten, dann «war schon fertig» (Stand 0) */
static void abschliessen(struct auftrag *a, int war) {   /* der Zustand ist schon FERTIG, die Sperre frei */
  struct libusb_transfer *t = a->t; struct leitung *l = a->l; const int fort = t->status == LIBUSB_TRANSFER_NO_DEVICE;
  int etwas = a->schon > 0;
  for (int i = 0; i < t->num_iso_packets; i++) if (t->iso_packet_desc[i].actual_length) etwas = 1;
  const int leer = war == ABBRECHEN && t->status == LIBUSB_TRANSFER_CANCELLED && !etwas;
  if (war != STILL && !leer) {
    uint32_t status = war == ABBRECHEN && a->rein && t->status == LIBUSB_TRANSFER_CANCELLED ? 0 : fehler(t->status);   /* gelesene Daten gelten */
    if (t->num_iso_packets > 0) {
      int n = t->num_iso_packets; uint32_t echt = 0, falsche = 0; struct teil *p = calloc((size_t)n, sizeof *p);
      uint8_t *von = a->puffer, *nach = a->puffer;
      for (int i = 0; p && i < n; i++) {
        struct libusb_iso_packet_descriptor *q = &t->iso_packet_desc[i];
        p[i] = (struct teil){htonl((uint32_t)(von - a->puffer)), htonl(q->length), htonl(q->actual_length), htonl(fehler(q->status))};
        if (q->status) falsche++;
        if (a->rein) { memmove(nach, von, q->actual_length); nach += q->actual_length; }   /* ohne Luecken schicken */
        von += q->length; echt += q->actual_length;
      }
      antworten(l, a->nr, p ? status : (uint32_t)-L_EPROTO, echt, p ? (uint32_t)n : 0, falsche, a->puffer, p && a->rein ? echt : 0, p);
      free(p);
    } else {
      const int steuer = t->type == LIBUSB_TRANSFER_TYPE_CONTROL;
      if (!status && a->rein && (a->flags & KURZ_FALSCH) && a->schon < a->laenge) status = (uint32_t)-L_EREMOTEIO;
      antworten(l, a->nr, status, (uint32_t)a->schon, 0, 0, a->puffer + (steuer ? 8 : 0), a->rein ? (size_t)a->schon : 0, NULL);
    }
  }
  if (war == ABBRECHEN) abgebrochen(l, a->abbruch, leer ? (uint32_t)-L_ECONNRESET : 0);
  if (fort) verloren(l);
  weg(a);
}
/* Was an diesem Anschluss wartet, der Reihe nach losschicken. Die Liste ist gesperrt. Was nicht losging, kommt zurueck und gehoert danach ohne Sperre in absagen() */
static struct auftrag *weiter(struct leitung *l, uint8_t ep) {
  struct auftrag *faul = NULL;
  for (struct auftrag *a = l->offen; ALLE_MIT && a; a = a->naechster)
    if (a->t->endpoint == ep && (a->mit || (!(ep & 15) && a->zustand != WARTET && a->zustand != FERTIG))) return NULL;
  for (struct auftrag *a = l->offen; a; a = a->naechster) {
    if (a->t->endpoint != ep || a->zustand != WARTET) continue;
    if (a->schon) { a->t->buffer = a->puffer + a->schon; a->t->length = a->laenge - a->schon; }
    const int r = libusb_submit_transfer(a->t);
    if (r) { a->zustand = FERTIG; a->t->status = r == LIBUSB_ERROR_NO_DEVICE ? LIBUSB_TRANSFER_NO_DEVICE : LIBUSB_TRANSFER_ERROR; a->kette = faul; faul = a; continue; }
    a->zustand = LAEUFT;
    if (ALLE_MIT && !(ep & 15)) break;
  }
  return faul;
}
static void absagen(struct auftrag *a, int war) { while (a) { struct auftrag *n = a->kette; abschliessen(a, war); a = n; } }
static void LIBUSB_CALL fertig(struct libusb_transfer *t) {
  struct auftrag *a = t->user_data; struct leitung *l = a->l; const int iso = t->num_iso_packets > 0; int nochmals = 0;
  pthread_mutex_lock(&l->liste);
  const int war = a->zustand, mit = a->mit; a->mit = 0;
  if (!iso) a->schon += t->actual_length;
  if (war == LAEUFT && t->status == LIBUSB_TRANSFER_CANCELLED) {   /* mitgerissen, das hat niemand verlangt */
    int voll = a->schon && (a->schon >= a->laenge || (a->rein && a->paket && a->schon % a->paket));   /* ein kurzes Paket ist immer das letzte */
    for (int i = 0; i < t->num_iso_packets; i++) if (t->iso_packet_desc[i].actual_length) voll = 1;   /* Ton und Bild: nie zweimal */
    if (t->endpoint & 15) { if (voll) t->status = LIBUSB_TRANSFER_COMPLETED; else nochmals = 1; }
    if (nochmals && !mit && ++a->nochmals > 50) nochmals = 0;   /* nicht unser Abbruch: nicht ewig probieren */
  }
  a->zustand = nochmals ? WARTET : FERTIG;
  struct auftrag *faul = weiter(l, t->endpoint);
  pthread_mutex_unlock(&l->liste);
  absagen(faul, LAEUFT);
  if (!nochmals) abschliessen(a, war);   /* sonst kann es a und l hier schon nicht mehr geben */
}
static const struct libusb_endpoint_descriptor *endpunkt(struct leitung *l, uint8_t adresse) {
  for (int i = 0; l->k && i < l->k->bNumInterfaces; i++)
    for (int j = 0; j < l->k->interface[i].num_altsetting; j++) {
      const struct libusb_interface_descriptor *t = &l->k->interface[i].altsetting[j];
      for (int e = 0; e < t->bNumEndpoints; e++) if (t->endpoint[e].bEndpointAddress == adresse) return &t->endpoint[e];
    }
  return NULL;
}
/* Vor dem Umstellen beenden, was an diesem Teil noch offen ist (-1 = am ganzen Geraet). Sonst kommt es als «Geraet weg» zurueck */
static int gehoert(struct leitung *l, uint8_t adresse, int teil) {
  if (teil < 0) return 1;
  for (int i = 0; l->k && i < l->k->bNumInterfaces; i++)
    for (int j = 0; j < l->k->interface[i].num_altsetting; j++) {
      const struct libusb_interface_descriptor *t = &l->k->interface[i].altsetting[j];
      for (int e = 0; t->bInterfaceNumber == teil && e < t->bNumEndpoints; e++) if (t->endpoint[e].bEndpointAddress == adresse) return 1;
    }
  return 0;
}
static void abbruch(struct leitung *l, struct auftrag *a) {   /* die Liste ist gesperrt, a ist am Geraet */
  if (libusb_cancel_transfer(a->t) || !ALLE_MIT || !(a->t->endpoint & 15)) return;
  for (struct auftrag *b = l->offen; b; b = b->naechster) if (b->t->endpoint == a->t->endpoint && b->zustand != WARTET && b->zustand != FERTIG) b->mit = 1;
}
static void beenden(struct leitung *l, int teil, int als) {
  struct auftrag *wartend = NULL;
  pthread_mutex_lock(&l->liste);
  for (struct auftrag *a = l->offen; a; a = a->naechster) {
    if (a->zustand == FERTIG || !gehoert(l, a->t->endpoint, teil)) continue;
    if (a->zustand == WARTET) { a->zustand = FERTIG; a->t->status = LIBUSB_TRANSFER_CANCELLED; a->kette = wartend; wartend = a; continue; }
    if (als == STILL || a->zustand == LAEUFT) a->zustand = als;
    abbruch(l, a);
  }
  pthread_mutex_unlock(&l->liste);
  absagen(wartend, als);
}
static void ruhe(struct leitung *l, int teil) {
  beenden(l, teil, BEENDET);
  for (int i = 0, offen = 1; offen && i < 1000; i++) {
    offen = 0;
    pthread_mutex_lock(&l->liste);
    for (struct auftrag *a = l->offen; a; a = a->naechster) if (gehoert(l, a->t->endpoint, teil)) offen++;
    pthread_mutex_unlock(&l->liste);
    if (offen) usleep(1000);
  }
}
/* nehmen: 1 = festhalten, 0 = dem Computer zurueckgeben, -1 = nur loslassen, zum Umstellen */
static void anschluesse(struct leitung *l, int nehmen) {
  for (int i = 0; l->k && i < l->k->bNumInterfaces; i++) {
    int nr = l->k->interface[i].altsetting[0].bInterfaceNumber;
    if (nehmen > 0) {
#ifndef __APPLE__
      libusb_detach_kernel_driver(l->h, nr);
#endif
      libusb_claim_interface(l->h, nr);
    } else libusb_release_interface(l->h, nr);
  }
#ifndef __APPLE__
  /* erst wenn alle Teile frei sind: ein Treiber will oft mehrere Teile zusammen */
  for (int i = 0; !nehmen && l->k && i < l->k->bNumInterfaces; i++) libusb_attach_kernel_driver(l->h, l->k->interface[i].altsetting[0].bInterfaceNumber);
#endif
}
/* Nach dem Umstellen erscheinen die Teile auf dem Mac erst einen Moment spaeter. Nimmt man sie zu frueh, stellt libusb von sich aus auf die
 * erste Konfiguration zurueck, und der Desktop spricht danach mit den falschen Anschluessen. libusb_kernel_driver_active sieht nur nach */
static void teile_abwarten(struct leitung *l) {
#ifdef __APPLE__
  usleep(100000);
  for (int i = 0, n = 0; l->k && i < l->k->bNumInterfaces && n < 40; n++)
    if (libusb_kernel_driver_active(l->h, l->k->interface[i].altsetting[0].bInterfaceNumber) == LIBUSB_ERROR_NOT_FOUND) usleep(50000); else i++;
#else
  (void)l;
#endif
}
static void ansehen(struct leitung *l) { if (l->k) libusb_free_config_descriptor(l->k); l->k = NULL; libusb_get_active_config_descriptor(libusb_get_device(l->h), &l->k); }
static int umstellen(struct leitung *l, int wert) {
  int r = 0, ist = 0;
  ruhe(l, -1);
  for (int mal = 0; mal < 3; mal++) {
    anschluesse(l, -1); r = libusb_set_configuration(l->h, wert ? wert : -1);
    ansehen(l); if (!r && wert) teile_abwarten(l);
    anschluesse(l, 1);
    if (r || !wert || libusb_get_configuration(l->h, &ist) || ist == wert) break;
  }
  return r;
}
/* Diese Anfragen muss die USB-Schicht dieses Computers selbst ausfuehren. 1 = erledigt */
static int besonders(struct leitung *l, const uint8_t *s, int *r) {
  const int wert = s[2] | s[3] << 8, ziel = s[4] | s[5] << 8;
  if (s[0] == 0x00 && s[1] == LIBUSB_REQUEST_SET_CONFIGURATION) {
    int ist = 0; libusb_get_configuration(l->h, &ist);
    if (ist == wert) { *r = 0; return 1; }
    *r = umstellen(l, wert); return 1;
  }
  if (s[0] == 0x01 && s[1] == LIBUSB_REQUEST_SET_INTERFACE) { ruhe(l, ziel); *r = libusb_set_interface_alt_setting(l->h, ziel, wert); return 1; }
  if (s[0] == 0x02 && s[1] == LIBUSB_REQUEST_CLEAR_FEATURE && wert == 0) { *r = libusb_clear_halt(l->h, (unsigned char)ziel); return 1; }
  return 0;
}
static int senden(struct leitung *l, struct kopf *k) {
  const uint32_t nr = ntohl(k->nr), flags = ntohl(k->a); const int rein = ntohl(k->richtung) != 0, n = (int)ntohl(k->b);
  int pakete = (int)ntohl(k->d); const uint8_t ep = (uint8_t)((ntohl(k->ep) & 15) | (rein ? 0x80 : 0));
  if (n < 0 || n > GROESSTES || pakete > 1024) return -1;
  if (pakete < 0) pakete = 0;
  const int steuer = !(ep & 15), vorn = steuer ? 8 : 0;
  struct auftrag *a = calloc(1, sizeof *a); struct teil *t = pakete ? calloc((size_t)pakete, sizeof *t) : NULL;
  if (a) a->puffer = calloc(1, (size_t)(n + vorn + 1));
  if (!a || !a->puffer || (pakete && !t) || (!rein && n && lesen(l->s, a->puffer + vorn, (size_t)n)) || (pakete && lesen(l->s, t, (size_t)pakete * sizeof *t))) { if (a) free(a->puffer); free(a); free(t); return -1; }
  a->l = l; a->nr = nr; a->flags = flags; a->rein = rein; a->laenge = n;
  l->letzter = nr;
  for (int i = 0; i < 16; i++) if (nr && l->voraus[i] == nr) { l->voraus[i] = 0; free(a->puffer); free(a); free(t); return 0; }
  a->t = libusb_alloc_transfer(pakete);
  int r = LIBUSB_ERROR_NO_MEM;
  if (a->t && steuer && besonders(l, k->setup, &r)) {
    antworten(l, nr, !r ? 0 : r == LIBUSB_ERROR_NO_DEVICE ? (uint32_t)-L_ESHUTDOWN : (uint32_t)-L_EPIPE, 0, 0, 0, NULL, 0, NULL);
    if (r == LIBUSB_ERROR_NO_DEVICE) verloren(l);
    libusb_free_transfer(a->t); free(a->puffer); free(a); free(t); return 0;
  }
  const struct libusb_endpoint_descriptor *e = steuer ? NULL : endpunkt(l, ep);
  if (a->t && (steuer || e)) {
    if (steuer) { memcpy(a->puffer, k->setup, 8); a->puffer[6] = (uint8_t)n; a->puffer[7] = (uint8_t)(n >> 8); libusb_fill_control_transfer(a->t, l->h, a->puffer, fertig, a, 0); }
    else a->paket = e->wMaxPacketSize & 0x7ff;
    if (e) switch (e->bmAttributes & 3) {
      case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS:
        libusb_fill_iso_transfer(a->t, l->h, ep, a->puffer, n, pakete, fertig, a, 0);
        for (int i = 0; i < pakete; i++) a->t->iso_packet_desc[i].length = ntohl(t[i].laenge);
        break;
      case LIBUSB_TRANSFER_TYPE_INTERRUPT: libusb_fill_interrupt_transfer(a->t, l->h, ep, a->puffer, n, fertig, a, 0); break;
      default: libusb_fill_bulk_transfer(a->t, l->h, ep, a->puffer, n, fertig, a, 0);
#ifdef __linux__
        if (!rein && (flags & NULLPAKET)) a->t->flags |= LIBUSB_TRANSFER_ADD_ZERO_PACKET;
#endif
    }
    int64_t summe = 0; for (int i = 0; i < a->t->num_iso_packets; i++) summe += a->t->iso_packet_desc[i].length;
    struct auftrag **ende = &l->offen, *faul = NULL; const int passt = summe <= n;
    pthread_mutex_lock(&l->liste);
    while (*ende) ende = &(*ende)->naechster;
    *ende = a;
    if (passt) faul = weiter(l, a->t->endpoint); else { a->zustand = FERTIG; a->t->status = LIBUSB_TRANSFER_ERROR; faul = a; }
    pthread_mutex_unlock(&l->liste);
    absagen(faul, LAEUFT);
  } else {
    antworten(l, nr, (uint32_t)-L_ENOENT, 0, 0, 0, NULL, 0, NULL);
    if (a->t) libusb_free_transfer(a->t);
    free(a->puffer); free(a);
  }
  free(t);
  return l->tot ? -1 : 0;
}
static void abbrechen(struct leitung *l, struct kopf *k) {   /* die Antwort kommt aus abschliessen(), erst dann steht fest, ob noch Daten da sind */
  const uint32_t ziel = ntohl(k->a); struct auftrag *a; int war = FERTIG;
  if ((int32_t)(ziel - l->letzter) > 0) {   /* den gibt es noch gar nicht: als abgebrochen melden und fallen lassen, wenn er kommt. Eine zweite Antwort, und Linux trennt das Geraet */
    l->voraus[l->voraus_n++ % 16] = ziel; abgebrochen(l, k->nr, (uint32_t)-L_ECONNRESET); return;
  }
  pthread_mutex_lock(&l->liste);
  for (a = l->offen; a && a->nr != ziel; a = a->naechster) ;
  if (a) war = a->zustand;
  if (a && war == FERTIG) a->nachher = k->nr;   /* die Antwort ist gerade unterwegs und muss zuerst ankommen, sonst trennt Linux das Geraet */
  else if (a) { a->abbruch = k->nr; a->zustand = war == WARTET ? FERTIG : ABBRECHEN; }
  if (war == WARTET) a->t->status = LIBUSB_TRANSFER_CANCELLED; else if (war != FERTIG) abbruch(l, a);
  pthread_mutex_unlock(&l->liste);
  if (war == WARTET) abschliessen(a, ABBRECHEN); else if (!a) abgebrochen(l, k->nr, 0);
}
static void *bedienen(void *p) {
  struct leitung l; memset(&l, 0, sizeof l); l.s = (int)(intptr_t)p;
  pthread_mutex_init(&l.liste, NULL); pthread_mutex_init(&l.schreiben, NULL); pthread_cond_init(&l.leer, NULL);
  uint8_t frage[40], ant[320]; memset(ant, 0, sizeof ant);
  libusb_device **alle = NULL, *d = NULL; struct libusb_device_descriptor b; char id[40] = "";
  uint32_t status = 1;
  if (lesen(l.s, frage, 40) || frage[2] != 0x80 || frage[3] != 0x03) goto ende;
  frage[39] = 0;
  ssize_t n = libusb_get_device_list(usb, &alle);
  for (ssize_t i = 0; i < n && !d; i++) { busid(alle[i], id, sizeof id); if (!strcmp(id, (char *)frage + 8) && !libusb_get_device_descriptor(alle[i], &b) && !ungeeignet(alle[i], &b)) d = alle[i]; }
  if (d && !libusb_open(d, &l.h)) {
#ifdef __APPLE__
    libusb_detach_kernel_driver(l.h, 0);   /* loest das ganze Geraet von macOS, braucht Verwalterrechte */
#endif
    ansehen(&l); teile_abwarten(&l); anschluesse(&l, 1);
    int ist = 0; if (l.k && !libusb_get_configuration(l.h, &ist) && ist != l.k->bConfigurationValue) umstellen(&l, l.k->bConfigurationValue);   /* libusb hat selbst eine andere eingestellt */
    pthread_mutex_lock(&aktive_sperre); l.naechste = aktive; aktive = &l; pthread_mutex_unlock(&aktive_sperre);
    status = 0;
  }
  ant[0] = 1; ant[1] = 0x11; ant[3] = 3; ant[7] = (uint8_t)status;
  if (status) { schreiben(l.s, ant, 8); goto ende; }
  snprintf((char *)ant + 8, 256, "/sys/devices/linvia/%s", id); snprintf((char *)ant + 264, 32, "%s", id);
  uint32_t w[3] = {htonl(libusb_get_bus_number(d)), htonl(libusb_get_device_address(d)), 0}; const int v = libusb_get_device_speed(d);
  w[2] = htonl(v == LIBUSB_SPEED_LOW ? 1 : v == LIBUSB_SPEED_FULL ? 2 : v == LIBUSB_SPEED_HIGH ? 3 : v == LIBUSB_SPEED_SUPER ? 5 : v >= LIBUSB_SPEED_SUPER_PLUS ? 6 : 3);
  memcpy(ant + 296, w, 12);
  uint16_t z[3] = {htons(b.idVendor), htons(b.idProduct), htons(b.bcdDevice)}; memcpy(ant + 308, z, 6);
  ant[314] = b.bDeviceClass; ant[315] = b.bDeviceSubClass; ant[316] = b.bDeviceProtocol; ant[317] = l.k ? l.k->bConfigurationValue : 1; ant[318] = b.bNumConfigurations; ant[319] = l.k ? l.k->bNumInterfaces : 0;
  if (schreiben(l.s, ant, 320)) goto ende;
  for (struct kopf k; !l.tot && !lesen(l.s, &k, sizeof k);) {
    if (ntohl(k.befehl) == SUBMIT) { if (senden(&l, &k)) break; }
    else if (ntohl(k.befehl) == UNLINK) abbrechen(&l, &k);
    else break;
  }
ende:
  pthread_mutex_lock(&aktive_sperre);
  for (struct leitung **p = &aktive; *p; p = &(*p)->naechste) if (*p == &l) { *p = l.naechste; break; }
  pthread_mutex_unlock(&aktive_sperre);
  if (l.h) {
    beenden(&l, -1, STILL);
    pthread_mutex_lock(&l.liste);
    while (l.offen) pthread_cond_wait(&l.leer, &l.liste);
    pthread_mutex_unlock(&l.liste);
    anschluesse(&l, 0);
#ifdef __APPLE__
    libusb_attach_kernel_driver(l.h, 0);
#endif
    if (l.k) libusb_free_config_descriptor(l.k);
    libusb_close(l.h);
  }
  if (alle) libusb_free_device_list(alle, 1);
  close(l.s); __sync_fetch_and_sub(&leitungen, 1);
  return NULL;
}
static void *ereignisse(void *p) { (void)p; for (;;) { struct timeval t = {1, 0}; libusb_handle_events_timeout(usb, &t); } return NULL; }
static int die_person(int s) {
  uid_t u = (uid_t)-1;
#ifdef __linux__
  struct { int32_t pid; uint32_t uid, gid; } c; socklen_t n = sizeof c;
  if (!getsockopt(s, SOL_SOCKET, SO_PEERCRED, &c, &n)) u = c.uid;
#else
  gid_t g; if (getpeereid(s, &u, &g)) u = (uid_t)-1;
#endif
  return u == person;
}
int main(int n, char **a) {
  signal(SIGPIPE, SIG_IGN);
  if (libusb_init_context(&usb, NULL, 0)) { fprintf(stderr, "USB ist nicht erreichbar.\n"); return 1; }
  if (n == 2 && !strcmp(a[1], "--liste")) return liste();
  if (n != 4 || strlen(a[1]) >= sizeof sockel) { fprintf(stderr, "Aufruf: linvia-usb --liste | linvia-usb SOCKEL UID PID\n"); return 2; }
  strcpy(sockel, a[1]); person = (uid_t)atoi(a[2]); const pid_t app = (pid_t)atoi(a[3]);
  if (app < 2) return 2;
  struct sockaddr_un o; memset(&o, 0, sizeof o); o.sun_family = AF_UNIX; strcpy(o.sun_path, sockel);
  unlink(sockel); umask(0177);
  const int s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s < 0 || bind(s, (struct sockaddr *)&o, sizeof o) || chown(sockel, person, (gid_t)-1) || listen(s, 8)) { perror(sockel); return 1; }
  if (libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) libusb_hotplug_register_callback(usb, LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT, 0, LIBUSB_HOTPLUG_MATCH_ANY, LIBUSB_HOTPLUG_MATCH_ANY, LIBUSB_HOTPLUG_MATCH_ANY, ausgesteckt, NULL, NULL);
  pthread_t f; pthread_create(&f, NULL, ereignisse, NULL);
  while (!kill(app, 0) || errno == EPERM) {   /* endet mit der App */
    struct timeval t = {2, 0}; fd_set g; FD_ZERO(&g); FD_SET(s, &g);
    if (select(s + 1, &g, NULL, NULL, &t) <= 0) continue;
    const int c = accept(s, NULL, NULL);
    if (c < 0) continue;
    if (!die_person(c)) { close(c); continue; }
    __sync_fetch_and_add(&leitungen, 1);
    if (pthread_create(&f, NULL, bedienen, (void *)(intptr_t)c)) { close(c); __sync_fetch_and_sub(&leitungen, 1); } else pthread_detach(f);
  }
  unlink(sockel);
  for (int i = 0; leitungen && i < 50; i++) usleep(100000);   /* die Geraete gehen zurueck an diesen Computer */
  return 0;
}
