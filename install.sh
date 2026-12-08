#!/usr/bin/env bash
# ============================================================================
#  XENIA Control - Instalador maestro
#  Ventiladores (3) + GPU 105W + CPU turbo, con cambio auto AC/bateria y GUI.
#  Para: XENIA 15G (Tongfang/Clevo, i7-14700HX + RTX 4060) en Ubuntu.
#  Uso:  sudo bash install.sh                 (instalar / actualizar)
#        sudo bash install.sh --uninstall
#        sudo bash install.sh --force-model   (otra placa: bajo tu riesgo)
# ============================================================================
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
BIN=/usr/local/bin
SYSD=/etc/systemd/system
APPS=/usr/share/applications
BOARD_EXPECTED="XENIA 15G"

ACTION=install
FORCE_MODEL=0
for a in "$@"; do
  case "$a" in
    --uninstall)   ACTION=uninstall ;;
    --force-model) FORCE_MODEL=1 ;;
    *) echo "Opcion desconocida: $a"; exit 1 ;;
  esac
done

if [[ $EUID -ne 0 ]]; then echo "Ejecuta con sudo:  sudo bash $0"; exit 1; fi

# --------------------------------------------------------------- desinstalar
if [[ "$ACTION" == "uninstall" ]]; then
  echo "== Desinstalando =="
  systemctl disable --now clevo-fand.service clevo-profiled.service 2>/dev/null || true
  systemctl disable clevo-profiled-resume.service 2>/dev/null || true
  rm -f "$SYSD"/clevo-fand.service "$SYSD"/clevo-profiled.service "$SYSD"/clevo-profiled-resume.service
  rm -f "$BIN"/clevo-fanctl "$BIN"/clevo-acpi-control "$BIN"/clevo-profiled "$BIN"/xenia-control
  rm -f "$APPS"/xenia-control.desktop "$APPS"/clevo-fan-gui.desktop "$APPS"/clevo-profile-gui.desktop
  rm -f /usr/share/icons/hicolor/scalable/apps/xenia-control.svg
  systemctl daemon-reload
  echo "Hecho. (Se conservan /etc/clevo-profile.conf, el grupo 'xenia' y la config del kernel.)"
  exit 0
fi

# ------------------------------------------------------ comprobar el modelo
BOARD=$(cat /sys/class/dmi/id/board_name 2>/dev/null || true)
ENV_LINE=""
if [[ "$BOARD" != "$BOARD_EXPECTED" ]]; then
  if [[ $FORCE_MODEL -ne 1 ]]; then
    echo "Este paquete es para la XENIA 15G (placa '$BOARD_EXPECTED')."
    echo "Tu placa es: '${BOARD:-desconocida}'."
    echo "Escribir en el EC o forzar perfiles ACPI en otro equipo puede dejarlo sin ventilacion."
    echo "Si sabes que tu equipo usa el mismo EC:  sudo bash $0 --force-model"
    exit 1
  fi
  echo "!! Placa '$BOARD' no verificada: instalando por --force-model"
  ENV_LINE="Environment=XENIA_FORCE=1"
fi

echo "== 1/8  Dependencias (apt) =="
export DEBIAN_FRONTEND=noninteractive
apt-get update -y >/dev/null 2>&1 || true
apt-get install -y build-essential dkms "linux-headers-$(uname -r)" \
                   acpi-call-dkms python3-gi gir1.2-gtk-3.0 >/dev/null
echo "   ok"

echo "== 2/8  Modulo acpi_call al arranque =="
echo acpi_call > /etc/modules-load.d/acpi_call.conf
modprobe acpi_call 2>/dev/null || true

echo "== 3/8  Grupo 'xenia' (quien puede controlar desde la GUI) =="
groupadd -f xenia
NEW_MEMBER=0
TARGET_USER="${SUDO_USER:-}"
if [[ -n "$TARGET_USER" && "$TARGET_USER" != "root" ]]; then
  if id -nG "$TARGET_USER" | tr ' ' '\n' | grep -qx xenia; then
    echo "   $TARGET_USER ya esta en el grupo"
  else
    usermod -aG xenia "$TARGET_USER"
    NEW_MEMBER=1
    echo "   $TARGET_USER agregado al grupo"
  fi
fi

echo "== 4/8  Compilando control de ventiladores =="
gcc -O2 -Wall -o "$BIN/clevo-fanctl" "$DIR/clevo-fanctl.c"

echo "== 5/8  Instalando binarios =="
install -m 755 "$DIR/clevo-acpi-control"    "$BIN/clevo-acpi-control"
install -m 755 "$DIR/clevo-profiled"        "$BIN/clevo-profiled"
install -m 755 "$DIR/xenia-control-gui.py"  "$BIN/xenia-control"
install -Dm 644 "$DIR/xenia-control.svg"    /usr/share/icons/hicolor/scalable/apps/xenia-control.svg
[[ -e /etc/clevo-profile.conf ]] || install -m 644 "$DIR/clevo-profile.conf" /etc/clevo-profile.conf

echo "== 6/8  Limpiando instalaciones previas sueltas =="
systemctl disable --now clevo-performance.service 2>/dev/null || true
systemctl disable clevo-performance-resume.service 2>/dev/null || true
rm -f "$SYSD"/clevo-performance.service "$SYSD"/clevo-performance-resume.service
rm -f "$APPS"/clevo-fan-gui.desktop "$APPS"/clevo-profile-gui.desktop

echo "== 7/8  Servicios systemd =="
# RestartPreventExitStatus=2: si la placa no coincide, el daemon sale con 2 y no se reinicia en bucle.
cat > "$SYSD/clevo-fand.service" <<EOF
[Unit]
Description=XENIA - control de ventiladores
After=multi-user.target
[Service]
Type=simple
${ENV_LINE}
ExecStart=/usr/local/bin/clevo-fanctl auto
Restart=on-failure
RestartSec=3
RestartPreventExitStatus=2
[Install]
WantedBy=multi-user.target
EOF

cat > "$SYSD/clevo-profiled.service" <<EOF
[Unit]
Description=XENIA - perfil rendimiento (GPU/CPU, auto AC/bateria)
After=multi-user.target
[Service]
Type=simple
${ENV_LINE}
ExecStartPre=/sbin/modprobe acpi_call
ExecStart=/usr/local/bin/clevo-profiled
Restart=on-failure
RestartSec=3
RestartPreventExitStatus=2
[Install]
WantedBy=multi-user.target
EOF

cat > "$SYSD/clevo-profiled-resume.service" <<'EOF'
[Unit]
Description=XENIA - reaplicar perfil al reanudar
After=suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target
[Service]
Type=oneshot
ExecStart=/bin/systemctl restart clevo-profiled.service
[Install]
WantedBy=suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target
EOF

cat > "$APPS/xenia-control.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=XENIA Control
Comment=Ventiladores, GPU y rendimiento
Exec=/usr/local/bin/xenia-control
Icon=xenia-control
Terminal=false
Categories=System;Settings;
EOF

# refrescar caches de iconos y lanzadores
gtk-update-icon-cache -f /usr/share/icons/hicolor >/dev/null 2>&1 || true
update-desktop-database >/dev/null 2>&1 || true

echo "== 8/8  Activando servicios =="
systemctl daemon-reload
systemctl enable clevo-fand.service clevo-profiled.service clevo-profiled-resume.service >/dev/null 2>&1
systemctl restart clevo-fand.service clevo-profiled.service

sleep 4
echo
echo "========================= LISTO ========================="
systemctl is-active clevo-fand.service    | sed 's/^/  clevo-fand    : /' || true
systemctl is-active clevo-profiled.service | sed 's/^/  clevo-profiled: /' || true
echo "  --- ventiladores ---"; sed 's/^/    /' /run/clevo-fand.status 2>/dev/null || echo "    (sin estado aun)"
echo "  --- rendimiento  ---"; sed 's/^/    /' /run/clevo-profile.status 2>/dev/null || echo "    (sin estado aun)"
echo "  --- permisos de control ---"; ls -l /run/clevo-fand.control /run/clevo-profile.control 2>/dev/null | sed 's/^/    /'
echo
echo "  GUI:  busca 'XENIA Control' en el menu, o corre:  xenia-control"
echo "  CLI:  clevo-fanctl read | clevo-acpi-control status"
if [[ $NEW_MEMBER -eq 1 ]]; then
  echo
  echo "  IMPORTANTE: cierra sesion y vuelve a entrar para que la GUI pueda"
  echo "  cambiar ajustes (tu usuario se acaba de agregar al grupo 'xenia')."
fi
echo "========================================================="
