# XENIA Control

Control completo de **XENIA 15G** (barebone Tongfang/Clevo, i7-14700HX + RTX 4060) en Ubuntu:

- **Ventiladores** con curva suave y silenciosa en reposo (25%), automático del BIOS o manual.
- **Perfil de firmware** "performance": límites de potencia altos para CPU (PL1/PL2 135/162 W) y GPU.
- **CPU** con Turbo + frecuencia máxima (y PL1/PL2 altos del perfil firmware).
- Cambio **automático según corriente/batería** (performance enchufado, ahorro en batería).
- Una sola **GUI** con pestañas (Ventiladores + Rendimiento) que muestra el estado real.

## Capturas

| Ventiladores | Modo manual | Rendimiento |
|:---:|:---:|:---:|
| ![Pestaña de ventiladores](docs/gui-ventiladores.png) | ![Modo manual](docs/gui-manual.png) | ![Pestaña de rendimiento](docs/gui-rendimiento.png) |

GUI en GTK4 + libadwaita: sigue el modo claro/oscuro y el color de acento de GNOME.

## Instalación (incluido tras formatear)

```bash
git clone https://github.com/ocrastroav/xenia-control
cd xenia-control
sudo bash install.sh
```

Instala dependencias (`build-essential`, `dkms`, headers del kernel, `acpi-call-dkms`,
`python3-gi`, `gir1.2-gtk-4.0`, `gir1.2-adw-1`), compila y prueba el daemon (`selftest`), instala el servicio
y la GUI, y arranca todo. Actualiza en sitio desde versiones anteriores.

Requisitos: Ubuntu, Secure Boot **desactivado** (para que cargue `acpi_call` sin firmar),
estar en **corriente** para el máximo rendimiento (en batería el firmware limita la GPU a 35 W).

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

## Opciones del instalador

| Opción | Qué hace |
|---|---|
| *(ninguna)* | Instala o actualiza, con el **GPU boost activado** (ver abajo). Respeta la elección previa si lo apagaste. |
| `--no-gpu-boost` | Apaga el GPU boost: `nvidia-powerd` enmascarado, GPU fija en 70 W. Se recuerda entre reinstalaciones. |
| `--gpu-boost` | Lo vuelve a activar. |
| `--keep-nvidia-powerd` | `nvidia-powerd` original (frena el CPU; el daemon lo deshace cada 30 s). No recomendado. |
| `--force-model` | Instalar en otra placa (bajo tu riesgo). |
| `--uninstall` | Desinstala y restaura `nvidia-powerd`. |

**GPU boost (por defecto):** Dynamic Boost de NVIDIA **sin** que pueda frenar el CPU. `nvidia-powerd`
corre sin permiso de escribir la frecuencia (`/sys/devices/system/cpu`) ni los límites de potencia (RAPL,
`/sys/devices/virtual/powercap`) del CPU, con su registro silenciado. Cuando la GPU trabaja sola usa hasta
**105 W**: **+3.7% a +16.5%** según la carga (más en cargas pesadas por MHz, como FP32 o juegos exigentes);
con CPU+GPU a la vez el resultado es igual que sin boost. En reposo cuesta ~0.06% de CPU y la GPU sigue en ~3 W.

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
- Curva automática **suave**: 25% hasta 57 °C y luego interpolada entre 40% (62 °C), 55% (67 °C),
  65% (73 °C), 78% (79 °C), 90% (85 °C) y 100% (90 °C). Sube como máximo 3%/s y baja 1%/s
  (desde 85 °C sube de golpe). Para bajar espera a que la temperatura caiga 4 °C, o a que se quede
  estable unos segundos: sin escalones audibles ni vaivén, y en reposo vuelve al 25%. En reposo a 25%: ~2200 rpm y CPU ~53 °C.
- **GPU, medido:** el driver permite hasta 105 W en perfil performance, pero sin Dynamic Boost el límite
  real es **70 W**. Con `nvidia-powerd` (Dynamic Boost) subió a 80 W y la GPU consumió como máximo ~79 W.
- **`nvidia-powerd` original frena el CPU:** al detectar carga de GPU baja el CPU a su reloj base
  (`scaling_max_freq` 2100/1500 MHz) y no lo devuelve. Medido con CPU+GPU a la vez: con él, CPU a
  38 W / 1.8 GHz y GPU ~74 W; sin él, CPU a 107 W / 3.3 GHz y GPU ~67 W. Por eso el GPU boost lo
  ejecuta sin acceso al CPU. El daemon además devuelve el límite de frecuencia al máximo si cualquier
  programa lo baja (revisión cada 30 s).
- **Carga pesada de GPU** (cuBLAS FP16, Tensor Cores): a 70 W queda frenada por potencia en ~2500 MHz
  (30.0 TFLOPS); con `--gpu-boost` llega a su reloj máximo real de 2610 MHz con ~77 W (31.1 TFLOPS, +3.7%).
  En FP32 (núcleos CUDA, más potencia por MHz) a 70 W queda en 2072 MHz (7.9 TFLOPS); con `--gpu-boost`
  sostiene **~102 W** (pico 105) a 2409 MHz (9.2 TFLOPS, **+16.5%**) con 71 °C. Con CPU+GPU a la vez el
  resultado es idéntico con o sin boost (GPU ~65 W, CPU ~105 W a 3.2 GHz) y la batería no se descarga.
  El cargador aguanta CPU (~107 W) y GPU a la vez sin descargar la batería.
- `nvidia-smi -pl` está bloqueado en laptops con driver ≥550.
- Tras actualizar el kernel no hace falta nada: `acpi-call-dkms` se reconstruye solo.

Basado en el trabajo de: clevo-indicator (SkyLandTW), tuxedo-drivers (TUXEDO Computers),
clevo-acpi-control (SilverKurali, protocolo `SCMD`).

## Licencia

**GPLv3** (ver `LICENSE`). El conocimiento del protocolo proviene de proyectos GPL
(clevo-indicator, tuxedo-drivers, clevo-acpi-control); el código de este repositorio es propio.

Sin garantía. Úsalo bajo tu propia responsabilidad: controla ventiladores y potencia del hardware.
