#!/bin/bash
# Baut xrdp 0.10.8 und xorgxrdp 0.10.5 fuer Ubuntu 24.04 aus den Debian-Quellen, mit sechs Änderungen:
# linvia-scharf: feinste RemoteFX-Stufe, richtiger Farbumfang bei H.264, H.264 auf Wunsch der App
# linvia-tempo: RemoteFX auf vier Kernen komprimieren
# linvia-geraete: Kanäle beim Trennen beenden, Ordner im Betrieb an- und abmelden
# linvia-bilder: Bilder in der Zwischenablage auch als PNG, sonst können Browser sie nicht einfügen
# linvia-dateien: Dateien über 2 GB in der Zwischenablage, und ein Lesefehler statt einer still gekürzten Datei
# linvia-grafik: ein Grafikchip zeichnet nur, das Bild wird einmal gelesen statt für jedes Kästchen
# Installiert dafuer Bauwerkzeuge, darum am besten in einem eigenen Testsystem ausfuehren.
# Aufruf: sudo server/xrdp/bauen.sh ZIELORDNER
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "Bitte mit sudo ausführen."; exit 1; }
. /etc/os-release; [ "$VERSION_CODENAME" = noble ] || { echo "Nur auf Ubuntu 24.04."; exit 1; }
Q=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; Z=$(cd "$1" && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; cd "$T"
export DEBIAN_FRONTEND=noninteractive DEBEMAIL=linvia@localhost DEBFULLNAME="Linvia Bau"
while read -r summe datei; do
  curl -fsSL --retry 3 -o "$datei" "https://snapshot.debian.org/file/$summe"; echo "$summe  $datei" | sha1sum -c --quiet -
done <<'X'
2941b1ee38a872addc87358f422dd75245e4d756 xrdp_0.10.8.orig.tar.gz
f61f06ef33fdbe222cbe27c52896317eda18beaf xrdp_0.10.8-1.debian.tar.xz
a968904e854f613c4edaf532bb798e95e898a357 xrdp_0.10.8-1.dsc
07eb2f6c0d55f1f9921081bafb6b3c3d84ca861c xorgxrdp_0.10.5.orig.tar.gz
f159bf688999f08f4d0a065a151553aecc420ec3 xorgxrdp_0.10.5-2.debian.tar.xz
659ed4fff45e51382c4ea85491456c1df437a890 xorgxrdp_0.10.5-2.dsc
X
apt-get -q update; apt-get -q -y install --no-install-recommends dpkg-dev devscripts build-essential fakeroot libepoxy-dev libgbm-dev xserver-xorg-core xserver-xorg-dev
sed -i '/xrdp_0.10.8.orig.tar.gz.asc/d' xrdp_0.10.8-1.dsc
apt-get -q -y build-dep ./xrdp_0.10.8-1.dsc
dpkg-source --no-check -x xrdp_0.10.8-1.dsc x; cd x
for p in linvia-scharf linvia-tempo linvia-geraete linvia-bilder linvia-dateien; do cp "$Q/$p.patch" debian/patches/; echo $p.patch >> debian/patches/series; done   # wendet dpkg-buildpackage selbst an
dch -b -D noble -v 0.10.8-1~linvia24.04.6 "Feinste RemoteFX-Stufe auf mehreren Kernen, H.264 mit richtigem Farbumfang, H.264 auf Wunsch des Clients, Bilder in der Zwischenablage als PNG, Dateien ueber 2 GB."
dpkg-buildpackage -b -uc -us -j"$(nproc)"; cd ..
# xorgxrdp braucht die Kopfdateien des neuen xrdp
printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d
apt-get -q -y install --no-install-recommends ./xrdp_*linvia24.04.6_amd64.deb; rm -f /usr/sbin/policy-rc.d
dpkg-source --no-check -x xorgxrdp_0.10.5-2.dsc y; cd y
apt-get -q -y build-dep . || true
cp "$Q/linvia-grafik.patch" debian/patches/; echo linvia-grafik.patch >> debian/patches/series
dch -b -D noble -v 1:0.10.5-2~linvia24.04.2 "Nachbau fuer Ubuntu 24.04, Bild vom Grafikchip in einem Zug lesen."; dpkg-buildpackage -b -uc -us -j"$(nproc)"; cd ..
cp xrdp_*linvia24.04.6_amd64.deb xorgxrdp_*linvia24.04.2_amd64.deb "$Z/"; ls -la "$Z"
