#!/usr/bin/python3
# XENIA Control - GUI (ventiladores + rendimiento) para el daemon xenia-controld.
# Lee /run/xenia/status; escribe /var/lib/xenia/fan y /var/lib/xenia/profile
# (sin root: requiere estar en el grupo 'xenia').
import os
import gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk, GLib

STATUS = "/run/xenia/status"
FAN_CTL = "/var/lib/xenia/fan"
PROF_CTL = "/var/lib/xenia/profile"
ICON = "/usr/share/icons/hicolor/scalable/apps/xenia-control.svg"

PROFILES = [
    ("auto",          "Auto (según energía)"),
    ("performance",   "Rendimiento  (máxima potencia)"),
    ("entertainment", "Entretenimiento  (equilibrado)"),
    ("saving",        "Ahorro"),
    ("quiet",         "Silencioso"),
]
PROFILE_LABEL = {k: v.split("  ")[0] for k, v in PROFILES}

NO_PERM = ("<span foreground='orange'>Solo lectura: tu usuario no está en el grupo "
           "'xenia'. Cierra sesión y vuelve a entrar tras instalar.</span>")
NO_DAEMON = "<span foreground='red'>El servicio xenia-controld no está activo</span>"
OVERRIDES = {
    "thermal":  "<span foreground='red'>Protección térmica: 100% hasta que baje la temperatura</span>",
    "failsafe": "<span foreground='red'>No se puede leer la temperatura: ventiladores al 100%</span>",
    "error":    "<span foreground='red'>El firmware rechazó el control: ventiladores en automático del BIOS</span>",
}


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


def val(st, key, unit):
    v = st.get(key, "")
    return "—" if not v or v.startswith("-") else "%s %s" % (v, unit)


def write_control(path, v):
    try:
        with open(path, "w") as f:
            f.write("%s\n" % v)
        return True
    except OSError:
        return False


class FanTab(Gtk.Grid):
    def __init__(self):
        super().__init__(column_spacing=12, row_spacing=10, margin=12)
        self._sync = False
        self.lbl = {k: Gtk.Label(label="—", xalign=0) for k in ("cpu", "gpu", "f1", "f2", "duty")}
        for r, (title, key) in enumerate((("CPU:", "cpu"), ("GPU:", "gpu"), ("Fan 1 (lateral):", "f1"),
                                          ("Fan 2 (lateral):", "f2"), ("Velocidad:", "duty"))):
            self.attach(Gtk.Label(label=title, xalign=0), 0, r, 1, 1)
            self.attach(self.lbl[key], 1, r, 2, 1)
        self.attach(Gtk.Label(label="(el fan central se controla igual, pero no reporta rpm)",
                              xalign=0), 0, 5, 3, 1)
        self.attach(Gtk.Separator(), 0, 6, 3, 1)

        self.rb_auto = Gtk.RadioButton.new_with_label_from_widget(None, "Automático (curva XENIA, silenciosa en reposo)")
        self.rb_bios = Gtk.RadioButton.new_with_label_from_widget(self.rb_auto, "Automático del BIOS")
        self.rb_manual = Gtk.RadioButton.new_with_label_from_widget(self.rb_auto, "Manual")
        self.radios = {"auto": self.rb_auto, "bios": self.rb_bios, "manual": self.rb_manual}
        for i, rb in enumerate((self.rb_auto, self.rb_bios, self.rb_manual)):
            rb.connect("toggled", self.on_mode)
            self.attach(rb, 0, 7 + i, 3, 1)

        self.scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 5)
        self.scale.set_value(60)
        self.scale.set_hexpand(True)
        for p in (0, 25, 50, 75, 100):
            self.scale.add_mark(p, Gtk.PositionType.BOTTOM, str(p))
        self.scale.connect("value-changed", self.on_slider)
        self.attach(self.scale, 0, 10, 3, 1)

        self.box = Gtk.Box(spacing=6)
        for name, pct in (("Silencioso 25%", 25), ("Medio 60%", 60), ("Turbo 100%", 100)):
            b = Gtk.Button(label=name)
            b.connect("clicked", self.on_preset, pct)
            self.box.pack_start(b, True, True, 0)
        self.attach(self.box, 0, 11, 3, 1)

        self.msg = Gtk.Label(xalign=0)
        self.msg.set_line_wrap(True)
        self.attach(self.msg, 0, 12, 3, 1)

    def on_mode(self, btn):
        if self._sync or not btn.get_active():
            return
        if btn is self.rb_manual:
            write_control(FAN_CTL, int(self.scale.get_value()))
        else:
            write_control(FAN_CTL, "auto" if btn is self.rb_auto else "bios")

    def on_slider(self, s):
        if not self._sync and self.rb_manual.get_active():
            write_control(FAN_CTL, int(s.get_value()))

    def on_preset(self, _b, pct):
        self._sync = True
        self.rb_manual.set_active(True)
        self.scale.set_value(pct)
        self._sync = False
        write_control(FAN_CTL, pct)

    def refresh(self, st):
        if st is None:
            self.msg.set_markup(NO_DAEMON)
            return
        self.lbl["cpu"].set_text(val(st, "cpu", "°C"))
        self.lbl["gpu"].set_text(val(st, "gpu", "°C"))
        self.lbl["f1"].set_text(val(st, "rpm1", "rpm"))
        self.lbl["f2"].set_text(val(st, "rpm2", "rpm"))
        mode = st.get("fan_mode", "auto")
        duty = st.get("duty", "")
        self.lbl["duty"].set_text("controlada por el BIOS" if mode == "bios" or duty.startswith("-")
                                  else "%s %%" % duty)

        can_write = os.access(FAN_CTL, os.W_OK)
        override = OVERRIDES.get(st.get("override", "none"))
        self.msg.set_markup(override or ("" if can_write else NO_PERM))

        self._sync = True
        self.radios.get(mode, self.rb_auto).set_active(True)
        if mode == "manual" and st.get("override") == "none" and duty.isdigit() \
                and not self.scale.has_focus():
            self.scale.set_value(int(duty))     # el deslizador refleja el valor real
        self._sync = False
        for w in (self.rb_auto, self.rb_bios, self.rb_manual, self.box):
            w.set_sensitive(can_write)
        self.scale.set_sensitive(can_write and mode == "manual")


class PerfTab(Gtk.Grid):
    def __init__(self):
        super().__init__(column_spacing=10, row_spacing=8, margin=12)
        self._sync = False
        self.lbl = {k: Gtk.Label(xalign=0) for k in ("ac", "actual", "cpu")}
        for r, (title, key) in enumerate((("Energía:", "ac"), ("Perfil activo:", "actual"), ("CPU:", "cpu"))):
            self.attach(Gtk.Label(label=title, xalign=0), 0, r, 1, 1)
            self.attach(self.lbl[key], 1, r, 1, 1)
        self.attach(Gtk.Separator(), 0, 3, 2, 1)

        self.radios = {}
        prev = None
        for i, (key, label) in enumerate(PROFILES):
            rb = Gtk.RadioButton.new_with_label_from_widget(prev, label)
            prev = rb
            rb.connect("toggled", self.on_toggle, key)
            self.attach(rb, 0, 4 + i, 2, 1)
            self.radios[key] = rb
        self.msg = Gtk.Label(xalign=0)
        self.msg.set_line_wrap(True)
        self.attach(self.msg, 0, 4 + len(PROFILES), 2, 1)

    def on_toggle(self, btn, key):
        if not self._sync and btn.get_active():
            write_control(PROF_CTL, key)

    def refresh(self, st):
        if st is None:
            self.msg.set_markup(NO_DAEMON)
            return
        self.lbl["ac"].set_text("Enchufado" if st.get("ac") == "1" else "Batería")
        target, actual = st.get("profile_target", "?"), st.get("profile_actual", "?")
        if st.get("profile_supported") != "1":
            text = "%s (el firmware no admite perfiles; solo CPU)" % PROFILE_LABEL.get(target, target)
        elif actual == target:
            text = PROFILE_LABEL.get(actual, actual)
        else:
            text = "%s → aplicando %s" % (PROFILE_LABEL.get(actual, actual), PROFILE_LABEL.get(target, target))
        self.lbl["actual"].set_text(text)
        self.lbl["cpu"].set_text("Turbo %s · máx %s MHz" % (st.get("turbo", "?"), st.get("cpumaxmhz", "?")))

        can_write = os.access(PROF_CTL, os.W_OK)
        self.msg.set_markup("" if can_write else NO_PERM)
        self._sync = True
        self.radios.get(st.get("profile_mode", "auto"), self.radios["auto"]).set_active(True)
        self._sync = False
        for rb in self.radios.values():
            rb.set_sensitive(can_write)


class App(Gtk.Window):
    def __init__(self):
        super().__init__(title="XENIA Control")
        self.set_border_width(8)
        self.set_default_size(400, -1)
        try:
            self.set_icon_from_file(ICON)
        except Exception:
            self.set_icon_name("xenia-control")
        nb = Gtk.Notebook()
        self.add(nb)
        self.fan = FanTab()
        self.perf = PerfTab()
        nb.append_page(self.fan, Gtk.Label(label="Ventiladores"))
        nb.append_page(self.perf, Gtk.Label(label="Rendimiento"))
        self.refresh()
        GLib.timeout_add_seconds(2, self.refresh)

    def refresh(self):
        st = read_status()
        self.fan.refresh(st)
        self.perf.refresh(st)
        return True


def main():
    w = App()
    w.connect("destroy", Gtk.main_quit)
    w.show_all()
    Gtk.main()


if __name__ == "__main__":
    main()
