# Quellen zu den freien Bausteinen

**mac-usb:** Das Zusatzprogramm `linvia-usb` enthält libusb 1.0.30 (LGPL 2.1), geändert mit `libusb-abbruch.patch`. So lässt es sich mit einer eigenen Fassung von libusb neu bauen:

```
curl -LO https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.tar.bz2
tar xjf libusb-1.0.30.tar.bz2 && patch -p1 -d libusb-1.0.30 -i "$PWD/libusb-abbruch.patch"
(cd libusb-1.0.30 && ./configure --prefix="$PWD/../fertig" --disable-shared --enable-static && make && make install)
clang -O2 -Ifertig/include/libusb-1.0 linvia-usb.c fertig/lib/libusb-1.0.a -framework IOKit -framework CoreFoundation -framework Security -lobjc -o linvia-usb
```

**server-xrdp:** Änderungen an xrdp 0.10.8 und xorgxrdp 0.10.5 samt Bauanleitung für Ubuntu 24.04. `sudo ./bauen.sh ZIELORDNER` lädt die Quellen von Debian, wendet die Änderungen an und baut die Pakete.
