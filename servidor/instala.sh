#!/bin/sh
# Instala/atualiza servidor + broker num Debian 13. Uso: MQTT_USER=x MQTT_PASS=y instala.sh root@SERVIDOR [arquivo OUI do nmap]
set -e
H=$1; O=${2:-/usr/share/nmap/nmap-mac-prefixes}; : "${MQTT_USER:?}" "${MQTT_PASS:?}"; cd "$(dirname "$0")"
ssh $H 'DEBIAN_FRONTEND=noninteractive apt-get install -y -qq mosquitto python3-paho-mqtt >/dev/null 2>&1
  id coletor >/dev/null 2>&1 || useradd -r -s /usr/sbin/nologin coletor; mkdir -p /opt/coletor/www /var/lib/coletor'
scp -q servidor.py sensor_linux.py $H:/opt/coletor/; scp -q www/index.html $H:/opt/coletor/www/
scp -q mosquitto-coletor.conf $H:/etc/mosquitto/conf.d/coletor.conf
scp -q coletor-servidor.service coletor-sensor.service $H:/etc/systemd/system/; scp -q "$O" $H:/var/lib/coletor/oui.txt
printf 'MQTT_HOST=127.0.0.1\nMQTT_USER=%s\nMQTT_PASS=%s\n' "$MQTT_USER" "$MQTT_PASS" | ssh $H 'umask 077; cat > /etc/coletor.env; . /etc/coletor.env
  mosquitto_passwd -b -c /etc/mosquitto/coletor.passwd "$MQTT_USER" "$MQTT_PASS"; chown mosquitto: /etc/mosquitto/coletor.passwd
  chmod 644 /etc/mosquitto/conf.d/coletor.conf; chmod -R a+rX /opt/coletor; chown -R coletor: /var/lib/coletor; chmod 755 /var/lib/coletor
  systemctl daemon-reload; systemctl enable -q mosquitto coletor-servidor; systemctl restart mosquitto coletor-servidor; systemctl try-restart coletor-sensor'
echo ok
