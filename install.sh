#!/usr/bin/env bash
# ============================================================================
#  XENIA Control - Instalador maestro
#  Ventiladores + perfil de firmware + CPU turbo, cambio auto AC/bateria y GUI.
#  Un solo daemon (xenia-controld) que usa solo el firmware y el kernel.
#  Para: XENIA 15G (Tongfang/Clevo, i7-14700HX + RTX 4060) en Ubuntu.
#  Uso:  sudo bash install.sh                 (instalar / actualizar)
#        sudo bash install.sh --uninstall
#        sudo bash install.sh --force-model   (otra placa: bajo tu riesgo)
#        sudo bash install.sh --no-gpu-boost  (apagar el Dynamic Boost de GPU; por defecto va activado)
#        sudo bash install.sh --gpu-boost     (volver a activarlo)
#        sudo bash install.sh --keep-nvidia-powerd  (nvidia-powerd original: frena el CPU)
# ============================================================================
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
BIN=/usr/local/bin
SYSD=/etc/systemd/system
APPS=/usr/share/applications
ICON=/usr/share/icons/hicolor/scalable/apps/xenia-control.svg
SHARE=/usr/share/xenia-control                  # iconos propios de la GUI
DESKTOP=$APPS/io.github.ocrastroav.XeniaControl.desktop   # mismo nombre que el ID de la app (icono en el dock)
BOARD_EXPECTED="XENIA 15G"

ACTION=install
FORCE_MODEL=0
KEEP_POWERD=0
GPU_BOOST=""                                  # "" = recordar la eleccion anterior (por defecto: on)
POWERD_MARK=/var/lib/xenia/.nvidia-powerd-masked
BOOST_MARK=/var/lib/xenia/gpu-boost
BOOST_CONF=/etc/systemd/system/nvidia-powerd.service.d/xenia-gpu-boost.conf
for a in "$@"; do
  case "$a" in
    --uninstall)   ACTION=uninstall ;;
    --force-model) FORCE_MODEL=1 ;;
    --keep-nvidia-powerd) KEEP_POWERD=1 ;;
    --gpu-boost)    GPU_BOOST=1 ;;
    --no-gpu-boost) GPU_BOOST=0 ;;
    *) echo "Opcion desconocida: $a"; exit 1 ;;
  esac
done

if [[ $EUID -ne 0 ]]; then echo "Ejecuta con sudo:  sudo bash $0"; exit 1; fi

# Quita todo lo de versiones anteriores (2 daemons + herramienta de terceros).
remove_legacy() {
  systemctl disable --now clevo-fand.service clevo-profiled.service \
                          clevo-profiled-resume.service clevo-performance.service \
                          clevo-performance-resume.service >/dev/null 2>&1 || true
  rm -f "$SYSD"/clevo-fand.service "$SYSD"/clevo-profiled.service "$SYSD"/clevo-profiled-resume.service \
        "$SYSD"/clevo-performance.service "$SYSD"/clevo-performance-resume.service
  rm -f "$BIN"/clevo-fanctl "$BIN"/clevo-profiled "$BIN"/clevo-acpi-control \
        "$BIN"/clevo-fan-gui "$BIN"/clevo-profile-gui
  rm -f "$APPS"/clevo-fan-gui.desktop "$APPS"/clevo-profile-gui.desktop "$APPS"/xenia-control.desktop
  rm -f /run/clevo-fand.* /run/clevo-profile.* /etc/modules-load.d/acpi_call.conf
}

# --------------------------------------------------------------- desinstalar
if [[ "$ACTION" == "uninstall" ]]; then
  echo "== Desinstalando =="
  systemctl disable --now xenia-controld.service >/dev/null 2>&1 || true
  remove_legacy
  rm -f "$SYSD"/xenia-controld.service "$BIN"/xenia-controld "$BIN"/xenia-control \
        "$DESKTOP" "$ICON" /etc/modules-load.d/xenia-control.conf
  rm -rf "$SHARE"
  rm -f "$BOOST_CONF" "$BOOST_MARK"
  rmdir "$(dirname "$BOOST_CONF")" 2>/dev/null || true
  if [[ -e $POWERD_MARK ]]; then
    systemctl unmask nvidia-powerd.service >/dev/null 2>&1 || true
    rm -f "$POWERD_MARK"
    echo "nvidia-powerd restaurado (desenmascarado)."
  fi
  systemctl daemon-reload
  echo "Hecho. Ventiladores devueltos al BIOS al detener el servicio."
  echo "(Se conservan /etc/xenia-control.conf, /var/lib/xenia y el grupo 'xenia'.)"
  exit 0
fi

# ------------------------------------------------------ comprobar el modelo
BOARD=$(cat /sys/class/dmi/id/board_name 2>/dev/null || true)
ENV_LINE=""
if [[ "$BOARD" != "$BOARD_EXPECTED" ]]; then
  if [[ $FORCE_MODEL -ne 1 ]]; then
    echo "Este paquete es para la XENIA 15G (placa '$BOARD_EXPECTED')."
    echo "Tu placa es: '${BOARD:-desconocida}'."
    echo "Los comandos ACPI de otro firmware pueden significar otra cosa."
    echo "Si sabes que tu equipo usa el mismo firmware:  sudo bash $0 --force-model"
    exit 1
  fi
  echo "!! Placa '$BOARD' no verificada: instalando por --force-model"
  ENV_LINE="Environment=XENIA_FORCE=1"
fi

echo "== 1/7  Dependencias (apt) =="
export DEBIAN_FRONTEND=noninteractive
apt-get update -y >/dev/null 2>&1 || true
apt-get install -y build-essential dkms "linux-headers-$(uname -r)" \
                   acpi-call-dkms python3-gi gir1.2-gtk-4.0 gir1.2-adw-1 >/dev/null
echo "   ok"

echo "== 2/7  Compilando y probando xenia-controld =="
BUILD=$(mktemp -d)
trap 'rm -rf "$BUILD"' EXIT
gcc -O2 -Wall -Wextra -Werror -o "$BUILD/xenia-controld" "$DIR/xenia-controld.c"
# Analisis estatico (GCC -fanalyzer). Avisa pero no bloquea: un GCC futuro con chequeos nuevos
# no debe impedir reinstalar tras formatear. El selftest de abajo si bloquea.
if AN=$(gcc -O2 -fanalyzer -Wall -Wextra -c -o /dev/null "$DIR/xenia-controld.c" 2>&1) && \
   ! grep -q "warning:" <<< "$AN"; then
  echo "   analizador estatico: sin avisos"
else
  echo "   AVISO del analizador estatico (no bloquea la instalacion):"
  grep -E "warning:|error:" <<< "$AN" | sed 's/^/     /'
fi
"$BUILD/xenia-controld" selftest | tail -1
"$BUILD/xenia-controld" selftest >/dev/null || { echo "selftest fallo: no instalo"; exit 1; }

echo "== 3/7  Modulos del kernel (acpi_call, ec_sys de solo lectura) =="
printf 'acpi_call\nec_sys\n' > /etc/modules-load.d/xenia-control.conf
modprobe acpi_call
modprobe ec_sys

echo "== 4/7  Grupo 'xenia' (quien puede cambiar ajustes desde la GUI) =="
groupadd -f xenia
NEW_MEMBER=0
TARGET_USER="${SUDO_USER:-}"
if [[ -n "$TARGET_USER" && "$TARGET_USER" != "root" ]]; then
  if id -nG "$TARGET_USER" | tr ' ' '\n' | grep -qx xenia; then
    echo "   $TARGET_USER ya esta en el grupo"
  else
    usermod -aG xenia "$TARGET_USER"; NEW_MEMBER=1
    echo "   $TARGET_USER agregado al grupo"
  fi
fi

echo "== 5/7  Quitando la version anterior (2 daemons) e instalando =="
remove_legacy
install -m 755 "$BUILD/xenia-controld"       "$BIN/xenia-controld"
install -m 755 "$DIR/xenia-control-gui.py"   "$BIN/xenia-control"
install -Dm 644 "$DIR/xenia-control.svg"     "$ICON"
install -Dm 644 -t "$SHARE/icons" "$DIR"/icons/*.svg
if [[ ! -e /etc/xenia-control.conf ]]; then
  if [[ -e /etc/clevo-profile.conf ]]; then          # migrar config anterior
    sed -e 's/^AC_PROFILE=/ac_profile=/' -e 's/^BAT_PROFILE=/bat_profile=/' \
        /etc/clevo-profile.conf > /etc/xenia-control.conf
    rm -f /etc/clevo-profile.conf
    echo "   config migrada a /etc/xenia-control.conf"
  else
    install -m 644 "$DIR/xenia-control.conf" /etc/xenia-control.conf
  fi
fi

echo "== Dynamic Boost de NVIDIA (nvidia-powerd) =="
# Medido en este equipo: nvidia-powerd original baja el CPU a su reloj base (scaling_max_freq) en
# cuanto la GPU trabaja y no lo devuelve. Modos:
#   boost (defecto)        : corre sin permiso de escribir la frecuencia ni los limites de potencia
#                            (RAPL) del CPU, con su registro silenciado (falla ~7 escrituras/s).
#                            GPU sola: hasta 105 W, +3.7% (Tensor) a +16.5% (FP32); CPU+GPU: igual.
#   mask  (--no-gpu-boost) : enmascarado. CPU libre, GPU a 70 W.
#   keep  (--keep-...)     : nvidia-powerd original (frena el CPU; el daemon lo deshace cada 30 s).
# La eleccion se guarda en $BOOST_MARK ("on"/"off"; un archivo vacio de versiones previas = on).
mkdir -p /var/lib/xenia
if [[ $KEEP_POWERD -eq 1 ]]; then PMODE=keep
elif [[ "$GPU_BOOST" == 1 ]]; then PMODE=boost
elif [[ "$GPU_BOOST" == 0 ]]; then PMODE=mask
elif [[ "$(cat "$BOOST_MARK" 2>/dev/null)" == off ]]; then PMODE=mask
else PMODE=boost; fi

if ! systemctl list-unit-files nvidia-powerd.service >/dev/null 2>&1; then
  echo "   nvidia-powerd no instalado"
else
  if [[ $PMODE != mask && "$(systemctl is-enabled nvidia-powerd.service 2>/dev/null)" == masked ]]; then
    systemctl unmask nvidia-powerd.service >/dev/null 2>&1 || true
  fi
  case $PMODE in
    mask)
      rm -f "$BOOST_CONF"; rmdir "$(dirname "$BOOST_CONF")" 2>/dev/null || true
      echo off > "$BOOST_MARK"
      systemctl daemon-reload
      if [[ "$(systemctl is-enabled nvidia-powerd.service 2>/dev/null)" != masked ]]; then
        systemctl mask --now nvidia-powerd.service >/dev/null 2>&1 && touch "$POWERD_MARK"
      fi
      echo "   GPU boost apagado (--no-gpu-boost): nvidia-powerd enmascarado. Activarlo: sudo bash $0 --gpu-boost" ;;
    boost)
      mkdir -p "$(dirname "$BOOST_CONF")"
      cat > "$BOOST_CONF" <<'EOF'
# XENIA Control (GPU boost): Dynamic Boost para la GPU sin dejar que nvidia-powerd frene el CPU,
# ni por frecuencia (cpufreq) ni por limites de potencia (RAPL / powercap).
[Service]
ReadOnlyPaths=/sys/devices/system/cpu /sys/devices/virtual/powercap
# nvidia-powerd registra un error (prioridad info) por cada escritura al CPU que se le niega
LogLevelMax=notice
EOF
      echo on > "$BOOST_MARK"; rm -f "$POWERD_MARK"
      systemctl daemon-reload
      systemctl restart nvidia-powerd.service
      echo "   GPU boost activado (por defecto): nvidia-powerd $(systemctl is-active nvidia-powerd), sin acceso al CPU. Apagarlo: --no-gpu-boost" ;;
    keep)
      rm -f "$BOOST_CONF" "$BOOST_MARK" "$POWERD_MARK"; rmdir "$(dirname "$BOOST_CONF")" 2>/dev/null || true
      systemctl daemon-reload
      systemctl start nvidia-powerd.service
      echo "   nvidia-powerd original (--keep-nvidia-powerd): frenara el CPU; el daemon lo deshace" ;;
  esac
fi

echo "== 6/7  Servicio systemd (con restricciones) =="
cat > "$SYSD/xenia-controld.service" <<EOF
[Unit]
Description=XENIA Control (ventiladores, perfil de firmware y CPU)
After=multi-user.target power-profiles-daemon.service

[Service]
Type=simple
${ENV_LINE}
ExecStart=$BIN/xenia-controld
Restart=on-failure
RestartSec=3
# 2 = placa no soportada, 3 = sin acpi_call: no reiniciar en bucle
RestartPreventExitStatus=2 3
RuntimeDirectory=xenia
RuntimeDirectoryMode=0755
StateDirectory=xenia
StateDirectoryMode=0755

# Endurecimiento: necesita root (acpi_call, ec_sys, sysfs del CPU), pero nada mas
NoNewPrivileges=yes
ProtectSystem=full
ProtectHome=yes
PrivateTmp=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
ProtectClock=yes
ProtectHostname=yes
RestrictAddressFamilies=AF_UNIX
RestrictNamespaces=yes
RestrictRealtime=yes
RestrictSUIDSGID=yes
LockPersonality=yes
MemoryDenyWriteExecute=yes
SystemCallArchitectures=native

[Install]
WantedBy=multi-user.target
EOF

cat > "$DESKTOP" <<'EOF'
[Desktop Entry]
Type=Application
Name=XENIA Control
Comment=Ventiladores, GPU y rendimiento
Keywords=ventilador;fan;gpu;cpu;rendimiento;temperatura;
Exec=/usr/local/bin/xenia-control
Icon=xenia-control
Terminal=false
Categories=System;Settings;
EOF
gtk-update-icon-cache -f /usr/share/icons/hicolor >/dev/null 2>&1 || true
update-desktop-database >/dev/null 2>&1 || true

echo "== 7/7  Activando =="
systemctl daemon-reload
systemctl enable xenia-controld.service >/dev/null 2>&1
systemctl restart xenia-controld.service

sleep 5
echo
echo "========================= LISTO ========================="
echo "  xenia-controld: $(systemctl is-active xenia-controld.service)"
sed 's/^/    /' /run/xenia/status 2>/dev/null || echo "    (sin estado aun)"
echo "  --- permisos de control ---"
ls -l /var/lib/xenia/fan /var/lib/xenia/profile 2>/dev/null | sed 's/^/    /'
echo "  --- registro ---"
journalctl -u xenia-controld -b --no-pager -n 6 -o cat 2>/dev/null | sed 's/^/    /'
echo
echo "  GUI: 'XENIA Control' en el menu, o:  xenia-control"
echo "  CLI: xenia-controld status"
PD_STATE=$(systemctl is-enabled nvidia-powerd 2>/dev/null || true)
[[ -e $BOOST_CONF ]] && PD_STATE="gpu-boost ($(systemctl is-active nvidia-powerd 2>/dev/null))"
echo "  nvidia-powerd: ${PD_STATE:-no-instalado} | limite CPU P-max: $(( $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq)/1000 )) MHz"
if [[ $NEW_MEMBER -eq 1 ]]; then
  echo
  echo "  IMPORTANTE: cierra sesion y vuelve a entrar para que la GUI pueda"
  echo "  cambiar ajustes (tu usuario se acaba de agregar al grupo 'xenia')."
fi
echo "========================================================="
