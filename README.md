# XENIA Control

Control completo de **XENIA 15G** (barebone Tongfang/Clevo, i7-14700HX + RTX 4060) en Ubuntu:

- 🌀 **Ventiladores** con curva silenciosa en reposo (25%), automático del BIOS o manual.
- 🎮 **GPU** desbloqueada a **105W** (perfil "performance" del firmware).
- ⚡ **CPU** con Turbo + frecuencia máxima (y PL1/PL2 altos del perfil firmware).
- 🔌 Cambio **automático según corriente/batería** (performance enchufado, ahorro en batería).
- 🖥️ Una sola **GUI** con pestañas (Ventiladores + Rendimiento) que muestra el estado real.

## Capturas

| Ventiladores | Rendimiento |
|:---:|:---:|
| ![Pestaña de ventiladores](docs/gui-ventiladores.png) | ![Pestaña de rendimiento](docs/gui-rendimiento.png) |

## Instalación (incluido tras formatear)

```bash
git clone https://github.com/ocrastroav/xenia-control
cd xenia-control
sudo bash install.sh
```

Instala dependencias (`build-essential`, `dkms`, headers del kernel, `acpi-call-dkms`,
`python3-gi`, `gir1.2-gtk-3.0`), compila y prueba el daemon (`selftest`), instala el servicio
y la GUI, y arranca todo. Actualiza en sitio desde versiones anteriores.

Requisitos: Ubuntu, Secure Boot **desactivado** (para que cargue `acpi_call` sin firmar),
estar en **corriente** para ver los 105W (en batería el firmware limita la GPU a 35W).

## Uso

- GUI: menú → **XENIA Control**, o `xenia-control`.
- Estado: `xenia-controld status`
- Cambiar sin GUI (si estás en el grupo `xenia`):
  - `echo 40 > /var/lib/xenia/fan` · `echo auto > /var/lib/xenia/fan` · `echo bios > /var/lib/xenia/fan`
  - `echo performance > /var/lib/xenia/profile` · `echo auto > /var/lib/xenia/profile`
- Perfil del modo Auto: `/etc/xenia-control.conf` (`ac_profile=`, `bat_profile=`), luego
  `sudo systemctl restart xenia-controld`.
- Registro: `journalctl -u xenia-controld`

Tus elecciones (modo de ventilador y perfil) se conservan al reiniciar.

## Arquitectura

Un solo daemon en C, `xenia-controld`, sin procesos hijos en su bucle (2 s). Habla con el
hardware **solo a través del firmware y del kernel**, nunca con puertos de E/S directos:

| Qué | Cómo |
|---|---|
| Temperaturas y rpm | `ec_sys` (debugfs del kernel, **solo lectura**, con su candado) |
| Fijar ventiladores | `\_SB.WMI.SCMD 0 0x68 <duty por canal>` vía `acpi_call` |
| Devolver al BIOS | `\_SB.WMI.SCMD 0 0x69 0xF` (al detener el servicio y en modo "bios") |
| Perfil de firmware | `\_SB.WMI.SCMD 0 0x79 0x190000NN`; lectura real en `\_SB.PC00.LPCB.EC.CPCM` |
| CPU | `intel_pstate/no_turbo`, `scaling_max_freq`; perfil de GNOME vía `busctl` |

El perfil se aplica **solo cuando cambia algo** (cargador, tu elección, reanudar de suspensión).
Cada 30 s solo **lee** el perfil real y lo corrige si no coincide; ya no pisa el menú de energía
de GNOME. La suspensión se detecta sin servicios extra (reloj BOOTTIME vs MONOTONIC).

## Seguridad

- **Protección térmica:** en manual, desde 85 °C los ventiladores van al 100% hasta bajar de 78 °C.
- **Lecturas fallidas:** si la temperatura del CPU no se lee 3 veces seguidas, ventiladores al 100%.
- **Firmware que no responde:** si rechaza el comando de ventilador 3 veces, el control vuelve al BIOS.
- **Al detener el servicio** los ventiladores vuelven al control automático del BIOS.
- **Permisos:** solo root y el grupo `xenia` pueden cambiar ajustes; las entradas se validan
  contra listas fijas. Sin el grupo, la GUI queda en solo lectura (cierra sesión tras instalar).
- **Modelo:** instalador y daemon solo actúan en la placa `XENIA 15G`
  (`--force-model` para otra, bajo tu riesgo).
- **systemd:** `NoNewPrivileges`, `ProtectSystem=full`, `ProtectHome`, `ProtectKernelModules`,
  `MemoryDenyWriteExecute`, `RestrictAddressFamilies=AF_UNIX`, entre otras.

## Desinstalar

```bash
sudo bash install.sh --uninstall
```

## Notas técnicas

- Comandos ACPI leídos del DSDT de este equipo y probados en él. `0x68` admite 4 canales;
  solo 2 ventiladores reportan rpm (`0xD0`–`0xD3` del EC), el central no tiene tacómetro.
- Curva automática: 25% hasta 60 °C, luego 40/55/65/78/90/100% con histéresis.
  En reposo a 25%: ~2200 rpm y CPU ~53 °C.
- `nvidia-smi -pl` está bloqueado en laptops con driver ≥550; el perfil de firmware es la vía.
- Tras actualizar el kernel no hace falta nada: `acpi-call-dkms` se reconstruye solo.

Basado en el trabajo de: clevo-indicator (SkyLandTW), tuxedo-drivers (TUXEDO Computers),
clevo-acpi-control (SilverKurali, protocolo `SCMD`).

## Licencia

**GPLv3** (ver `LICENSE`). El conocimiento del protocolo proviene de proyectos GPL
(clevo-indicator, tuxedo-drivers, clevo-acpi-control); el código de este repositorio es propio.

Sin garantía. Úsalo bajo tu propia responsabilidad: controla ventiladores y potencia del hardware.
