#!/usr/bin/python3
# XENIA Control - GUI (GTK4 + libadwaita) para el daemon xenia-controld.
# Lee /run/xenia/status; escribe /var/lib/xenia/fan y /var/lib/xenia/profile
# (sin root: requiere estar en el grupo 'xenia').
import os
import sys
import time

import gi
gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, Gdk, GLib, Gtk  # noqa: E402

APP_ID = "io.github.ocrastroav.XeniaControl"
STATUS = "/run/xenia/status"
FAN_CTL = "/var/lib/xenia/fan"
PROF_CTL = "/var/lib/xenia/profile"
BOOST_STATE = "/var/lib/xenia/gpu-boost"
ICON_DIRS = (os.path.join(os.path.dirname(os.path.realpath(__file__)), "icons"),
             "/usr/share/xenia-control/icons")

FAN_MODES = (
    ("auto",   "Curva XENIA", "xenia-fan-symbolic"),
    ("bios",   "BIOS",        "xenia-cpu-symbolic"),
    ("manual", "Manual",      "emblem-system-symbolic"),
)
PRESETS = (("Silencioso", 25), ("Medio", 60), ("Turbo", 100))

PROFILES = (
    ("auto",          "Automático",      "Rendimiento enchufado, silencioso en batería", "ac-adapter-symbolic"),
    ("performance",   "Rendimiento",     "Máxima potencia de CPU y GPU",                 "power-profile-performance-symbolic"),
    ("entertainment", "Entretenimiento", "Equilibrado",                                  "power-profile-balanced-symbolic"),
    ("saving",        "Ahorro",          "Menor consumo",                                "battery-good-symbolic"),
    ("quiet",         "Silencioso",      "Mínimo consumo, sin turbo",                    "power-profile-power-saver-symbolic"),
)
PROFILE_NAME = {k: t for k, t, _, _ in PROFILES}
PROFILE_ICON = {k: i for k, _, _, i in PROFILES}

OVERRIDES = {
    "thermal":  "Protección térmica: ventiladores al 100 % hasta que baje la temperatura",
    "failsafe": "No se puede leer la temperatura: ventiladores al 100 %",
    "error":    "El firmware rechazó el control: ventiladores en automático del BIOS",
}
NO_DAEMON = "El servicio xenia-controld no está activo"
NO_PERM = "Solo lectura: tu usuario no está en el grupo «xenia». Cierra sesión y vuelve a entrar."


# ------------------------------------------------------------------ datos
def read_status():
    d = {}
    try:
        with open(STATUS) as f:
            for line in f:
                k, sep, v = line.strip().partition("=")
                if sep:
                    d[k] = v
    except OSError:
        return None
    return d


def read_text(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return None


def writable(path):
    return os.access(path, os.W_OK)


def write_control(path, value):
    try:
        with open(path, "w") as f:
            f.write("%s\n" % value)
        return True
    except OSError:
        return False


def num(st, key):
    try:
        v = int(st.get(key, ""))
    except (TypeError, ValueError):
        return None
    return v if v >= 0 else None


def temp_level(t):
    if t is None:
        return None
    return "error" if t >= 85 else "warning" if t >= 75 else None


# ------------------------------------------------------------------ widgets
class StatCard(Gtk.Box):
    """Tarjeta con icono, titulo pequeño, valor grande y detalle."""

    def __init__(self, icon, caption):
        super().__init__(orientation=Gtk.Orientation.VERTICAL)
        self.add_css_class("card")
        inner = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4,
                        margin_top=12, margin_bottom=12, margin_start=14, margin_end=14)
        head = Gtk.Box(spacing=6)
        self.icon = Gtk.Image.new_from_icon_name(icon)
        self.icon.add_css_class("dim-label")
        cap = Gtk.Label(label=caption, xalign=0)
        cap.add_css_class("caption-heading")
        cap.add_css_class("dim-label")
        head.append(self.icon)
        head.append(cap)
        self.value = Gtk.Label(label="—", xalign=0, ellipsize=3)
        self.value.add_css_class("title-2")
        self.value.add_css_class("numeric")
        self.detail = Gtk.Label(label=" ", xalign=0, ellipsize=3)
        self.detail.add_css_class("caption")
        self.detail.add_css_class("dim-label")
        for w in (head, self.value, self.detail):
            inner.append(w)
        self.append(inner)

    def update(self, value, detail=" ", level=None, icon=None):
        self.value.set_label(value)
        self.detail.set_label(detail or " ")
        for c in ("success", "warning", "error"):
            self.value.remove_css_class(c)
        if level:
            self.value.add_css_class(level)
        if icon:
            self.icon.set_from_icon_name(icon)


def card_grid(cards):
    grid = Gtk.Grid(column_spacing=12, row_spacing=12, column_homogeneous=True, row_homogeneous=True)
    for i, c in enumerate(cards):
        grid.attach(c, i % 2, i // 2, 1, 1)
    return grid


def icon_label(icon, text):
    box = Gtk.Box(spacing=6, halign=Gtk.Align.CENTER)
    box.append(Gtk.Image.new_from_icon_name(icon))
    box.append(Gtk.Label(label=text))
    return box


# ------------------------------------------------------------------ pagina: ventiladores
class FanPage(Adw.PreferencesPage):
    def __init__(self):
        super().__init__()
        self._sync = False
        self._user_until = 0.0     # no pisar el deslizador mientras el usuario lo mueve
        self._debounce = 0
        self._last_duty = None     # ultima velocidad conocida (para entrar a Manual sin saltos)

        self.c_cpu = StatCard("xenia-temp-symbolic", "CPU")
        self.c_gpu = StatCard("xenia-temp-symbolic", "GPU")
        self.c_f1 = StatCard("xenia-fan-symbolic", "Ventilador 1")
        self.c_f2 = StatCard("xenia-fan-symbolic", "Ventilador 2")
        g = Adw.PreferencesGroup()
        g.add(card_grid((self.c_cpu, self.c_gpu, self.c_f1, self.c_f2)))
        self.add(g)

        g = Adw.PreferencesGroup(title="Velocidad")
        self.speed = Adw.ActionRow(title="—")
        self.level = Gtk.LevelBar(min_value=0, max_value=100, valign=Gtk.Align.CENTER, width_request=150)
        self.speed.add_suffix(self.level)
        g.add(self.speed)
        self.add(g)

        g = Adw.PreferencesGroup(title="Modo",
                                 description="El ventilador central se controla igual, pero no reporta rpm.")
        self.modes = Adw.ToggleGroup()
        for name, label, icon in FAN_MODES:
            self.modes.add(Adw.Toggle(name=name, child=icon_label(icon, label)))
        self.modes.connect("notify::active-name", self.on_mode)
        g.add(self.modes)
        self.add(g)

        self.manual = Adw.PreferencesGroup(title="Velocidad manual")
        row = Adw.ActionRow(title="Ventiladores")
        self.scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 5)
        self.scale.set_hexpand(True)
        self.scale.set_draw_value(True)
        self.scale.set_digits(0)
        self.scale.set_value_pos(Gtk.PositionType.LEFT)
        self.scale.set_format_value_func(lambda _s, v: "%d %%" % v)
        self.scale.set_value(60)
        self.scale.connect("value-changed", self.on_scale)
        row.add_suffix(self.scale)
        self.manual.add(row)
        presets = Gtk.Box(homogeneous=True, margin_top=12)
        presets.add_css_class("linked")
        for name, pct in PRESETS:
            b = Gtk.Button(label="%s · %d %%" % (name, pct))
            b.connect("clicked", self.on_preset, pct)
            presets.append(b)
        self.manual.add(presets)
        self.add(self.manual)

    def on_mode(self, *_):
        if self._sync:
            return
        name = self.modes.get_active_name()
        if name == "manual":
            # Entrar a Manual en la velocidad actual (redondeada a 5 %), o 60 % si venia del BIOS.
            pct = 60 if self._last_duty is None else max(5, min(100, int(round(self._last_duty / 5.0)) * 5))
            self._user_until = time.monotonic() + 4
            self._sync = True
            self.scale.set_value(pct)
            self._sync = False
            write_control(FAN_CTL, pct)
        else:
            write_control(FAN_CTL, name)
        self.manual.set_visible(name == "manual")

    def on_scale(self, *_):
        if self._sync or self.modes.get_active_name() != "manual":
            return
        self._user_until = time.monotonic() + 4
        if self._debounce:
            GLib.source_remove(self._debounce)
        self._debounce = GLib.timeout_add(250, self._write_scale)

    def _write_scale(self):
        self._debounce = 0
        write_control(FAN_CTL, int(self.scale.get_value()))
        return False

    def on_preset(self, _b, pct):
        self._user_until = time.monotonic() + 4
        self._sync = True
        self.scale.set_value(pct)
        self._sync = False
        write_control(FAN_CTL, pct)

    def update(self, st, can_write):
        if st is None:
            for c in (self.c_cpu, self.c_gpu, self.c_f1, self.c_f2):
                c.update("—")
            self.speed.set_title("—")
            return
        cpu, gpu, r1, r2 = num(st, "cpu"), num(st, "gpu"), num(st, "rpm1"), num(st, "rpm2")
        self.c_cpu.update("—" if cpu is None else "%d °C" % cpu, "Procesador", temp_level(cpu))
        self.c_gpu.update("—" if gpu is None else "%d °C" % gpu, "Gráfica", temp_level(gpu))
        self.c_f1.update("—" if r1 is None else "%d rpm" % r1, "Lateral")
        self.c_f2.update("—" if r2 is None else "%d rpm" % r2, "Lateral")

        mode = st.get("fan_mode", "auto")
        duty = num(st, "duty")
        override = st.get("override", "none")
        self._last_duty = duty if mode != "bios" else None
        if mode == "bios" or duty is None:
            self.speed.set_title("Automática del BIOS")
            self.speed.set_subtitle("El firmware decide según la temperatura")
            self.level.set_visible(False)
        else:
            target = num(st, "target")
            if mode == "auto" and target is not None and target != duty:
                curve = "Curva XENIA · %s a %d %%" % ("subiendo" if target > duty else "bajando", target)
            else:
                curve = "Curva XENIA según la temperatura"
            self.speed.set_title("%d %%" % duty)
            self.speed.set_subtitle({"thermal": "Protección térmica activa",
                                     "failsafe": "Sin lectura de temperatura"}.get(
                override, curve if mode == "auto" else "Fijada manualmente"))
            self.level.set_visible(True)
            self.level.set_value(duty)

        self._sync = True
        self.modes.set_active_name(mode)
        if mode == "manual" and override == "none" and duty is not None \
                and time.monotonic() > self._user_until:
            self.scale.set_value(duty)
        self._sync = False
        self.manual.set_visible(mode == "manual")
        self.modes.set_sensitive(can_write)
        self.manual.set_sensitive(can_write)


# ------------------------------------------------------------------ pagina: rendimiento
class PerfPage(Adw.PreferencesPage):
    def __init__(self):
        super().__init__()
        self._sync = False

        self.c_power = StatCard("ac-adapter-symbolic", "Energía")
        self.c_prof = StatCard("power-profile-performance-symbolic", "Perfil activo")
        self.c_cpu = StatCard("xenia-cpu-symbolic", "CPU")
        self.c_gpu = StatCard("xenia-bolt-symbolic", "GPU boost")
        g = Adw.PreferencesGroup()
        g.add(card_grid((self.c_power, self.c_prof, self.c_cpu, self.c_gpu)))
        self.add(g)

        self.group = Adw.PreferencesGroup(title="Perfil")
        self.radios = {}
        first = None
        for key, title, subtitle, icon in PROFILES:
            row = Adw.ActionRow(title=title, subtitle=subtitle)
            row.add_prefix(Gtk.Image.new_from_icon_name(icon))
            check = Gtk.CheckButton(valign=Gtk.Align.CENTER)
            if first:
                check.set_group(first)
            else:
                first = check
            check.connect("toggled", self.on_toggle, key)
            row.add_suffix(check)
            row.set_activatable_widget(check)
            self.group.add(row)
            self.radios[key] = check
        self.add(self.group)

    def on_toggle(self, check, key):
        if not self._sync and check.get_active():
            write_control(PROF_CTL, key)

    def update(self, st, can_write):
        boost = read_text(BOOST_STATE)
        self.c_gpu.update("Apagado" if boost == "off" else "Activado",
                          "Fija en 70 W" if boost == "off" else "Hasta 105 W, sin frenar el CPU")
        if st is None:
            for c in (self.c_power, self.c_prof, self.c_cpu):
                c.update("—")
            return
        ac = st.get("ac") == "1"
        self.c_power.update("Enchufado" if ac else "Batería", " ",
                            icon="ac-adapter-symbolic" if ac else "battery-good-symbolic")
        target, actual = st.get("profile_target", "?"), st.get("profile_actual", "?")
        if st.get("profile_supported") != "1":
            detail = "Firmware sin perfiles: solo CPU"
        elif actual != target:
            detail = "Aplicando %s…" % PROFILE_NAME.get(target, target)
        else:
            detail = "Confirmado por el firmware"
        self.c_prof.update(PROFILE_NAME.get(actual, actual), detail,
                           icon=PROFILE_ICON.get(actual, "power-profile-balanced-symbolic"))
        mhz = num(st, "cpumaxmhz")
        self.c_cpu.update("Turbo" if st.get("turbo") == "on" else "Sin turbo",
                          "Hasta %.1f GHz" % (mhz / 1000) if mhz else " ")

        self._sync = True
        self.radios.get(st.get("profile_mode", "auto"), self.radios["auto"]).set_active(True)
        self._sync = False
        self.group.set_sensitive(can_write)


# ------------------------------------------------------------------ ventana y app
class Window(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="XENIA Control", default_width=470, default_height=700)
        self.stack = Adw.ViewStack()
        self.fan = FanPage()
        self.perf = PerfPage()
        self.stack.add_titled_with_icon(self.fan, "fans", "Ventiladores", "xenia-fan-symbolic")
        self.stack.add_titled_with_icon(self.perf, "perf", "Rendimiento", "power-profile-performance-symbolic")
        header = Adw.HeaderBar(title_widget=Adw.ViewSwitcher(stack=self.stack,
                                                             policy=Adw.ViewSwitcherPolicy.WIDE))
        self.banner = Adw.Banner()
        view = Adw.ToolbarView()
        view.add_top_bar(header)
        view.add_top_bar(self.banner)
        view.set_content(self.stack)
        self.set_content(view)
        self.refresh()
        GLib.timeout_add_seconds(2, self.refresh)

    def refresh(self):
        st = read_status()
        can_fan, can_prof = writable(FAN_CTL), writable(PROF_CTL)
        self.fan.update(st, can_fan)
        self.perf.update(st, can_prof)
        if st is None:
            msg = NO_DAEMON
        elif st.get("override") in OVERRIDES:
            msg = OVERRIDES[st["override"]]
        elif not (can_fan and can_prof):
            msg = NO_PERM
        else:
            msg = ""
        self.banner.set_title(msg)
        self.banner.set_revealed(bool(msg))
        return True


class App(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID)

    def do_startup(self):
        Adw.Application.do_startup(self)
        theme = Gtk.IconTheme.get_for_display(Gdk.Display.get_default())
        for d in ICON_DIRS:
            if os.path.isdir(d):
                theme.add_search_path(d)
        Gtk.Window.set_default_icon_name("xenia-control")

    def do_activate(self):
        win = self.props.active_window or Window(self)
        win.present()


def main():
    return App().run(sys.argv)


if __name__ == "__main__":
    sys.exit(main())
