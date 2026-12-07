# LVGL demo for the M5Stack Tab5: copy it to the microSD card, then
#   import lvgl_demo          (lvgl_demo.main() runs it again)
#
# A small control panel: backlight slider, battery gauge, a live chart of the
# accelerometer, and a text box for the keyboard. Works with touch alone or
# with the Tab5 Keyboard (Tab / Shift+Tab move between widgets, arrows and
# Enter use them). Quit (or Ctrl+C) ends it and gives back the terminal.

import lvgl as lv
import tab5
from tab5 import display, imu, ui


def card(parent, title, grow=1):
    c = lv.obj(parent)
    c.set_flex_grow(grow)
    c.set_height(lv.pct(100))
    c.set_flex_flow(lv.FLEX_FLOW.COLUMN)
    c.set_style_pad_row(16, 0)
    c.remove_flag(lv.obj.FLAG.SCROLLABLE)
    t = lv.label(c)
    t.set_text(title)
    t.set_style_text_font(lv.font_montserrat_28, 0)
    return c


def main():
    ui.init()
    scr = lv.screen_active()
    scr.set_style_bg_color(lv.color_hex(0xE8ECF2), 0)
    scr.set_flex_flow(lv.FLEX_FLOW.COLUMN)
    scr.set_style_pad_all(20, 0)
    scr.set_style_pad_row(20, 0)

    # Title bar: name on the left, Quit on the right.
    bar = lv.obj(scr)
    bar.set_size(lv.pct(100), lv.SIZE_CONTENT)
    bar.set_style_pad_all(12, 0)
    bar.remove_flag(lv.obj.FLAG.SCROLLABLE)
    title = lv.label(bar)
    title.set_text(lv.SYMBOL.HOME + "  Tab5 + LVGL " + "%d.%d" % (lv.version_major(), lv.version_minor()))
    title.set_style_text_font(lv.font_montserrat_32, 0)
    title.align(lv.ALIGN.LEFT_MID, 0, 0)
    quit_btn = lv.button(bar)
    quit_btn.align(lv.ALIGN.RIGHT_MID, 0, 0)
    quit_btn.set_style_bg_color(lv.palette_main(lv.PALETTE.RED), 0)
    lv.label(quit_btn).set_text(lv.SYMBOL.CLOSE + " Quit")
    quit_btn.add_event_cb(lambda e: ui.stop(), lv.EVENT.CLICKED, None)

    row = lv.obj(scr)
    row.set_width(lv.pct(100))
    row.set_flex_grow(1)
    row.set_flex_flow(lv.FLEX_FLOW.ROW)
    row.set_style_pad_column(20, 0)
    row.set_style_pad_all(0, 0)
    row.set_style_bg_opa(lv.OPA.TRANSP, 0)
    row.set_style_border_width(0, 0)
    row.remove_flag(lv.obj.FLAG.SCROLLABLE)

    # Left: backlight and battery.
    left = card(row, lv.SYMBOL.SETTINGS + "  Board")
    lv.label(left).set_text("Backlight")
    light = lv.slider(left)
    light.set_width(lv.pct(95))
    light.set_range(5, 100)
    light.set_value(max(5, tab5.brightness()), 0)  # 0: no animation
    light_val = lv.label(left)
    light_val.set_text("%d %%" % light.get_value())

    def on_light(e):
        v = light.get_value()
        tab5.brightness(v)
        light_val.set_text("%d %%" % v)

    light.add_event_cb(on_light, lv.EVENT.VALUE_CHANGED, None)

    lv.label(left).set_text("Battery")
    batt = lv.bar(left)
    batt.set_width(lv.pct(95))
    batt.set_height(28)
    batt_val = lv.label(left)

    def update_battery(t=None):
        try:
            pct, volts, ma = tab5.battery()
        except Exception:
            batt_val.set_text("not available")
            return
        batt.set_value(pct, 0)
        charge = (lv.SYMBOL.CHARGE + " charging, ") if ma > 0 else ""
        batt_val.set_text("%s%d %%  %.2f V  %d mA" % (charge, pct, volts, ma))

    update_battery()
    lv.timer_create(update_battery, 2000, None)

    # Middle: accelerometer chart, 10 samples a second (each redraws the chart,
    # tens of milliseconds of drawing in software).
    mid = card(row, lv.SYMBOL.LOOP + "  Accelerometer", grow=2)
    chart = lv.chart(mid)
    chart.set_width(lv.pct(100))
    chart.set_flex_grow(1)
    chart.set_type(lv.chart.TYPE.LINE)
    chart.set_point_count(60)
    chart.set_axis_range(lv.chart.AXIS.PRIMARY_Y, -200, 200)
    chart.set_div_line_count(5, 0)
    chart.set_style_size(0, 0, lv.PART.INDICATOR)  # lines without dots
    colours = (lv.PALETTE.RED, lv.PALETTE.GREEN, lv.PALETTE.BLUE)
    series = [chart.add_series(lv.palette_main(c), lv.chart.AXIS.PRIMARY_Y) for c in colours]
    legend = lv.label(mid)
    legend.set_text("x  y  z   (+-2 g)")
    legend.set_style_text_font(lv.font_montserrat_20, 0)

    def sample(t):
        try:
            acc = imu.acceleration()
        except Exception:
            return
        for s, a in zip(series, acc):
            chart.set_next_value(s, int(a * 100))
        legend.set_text("x %+.2f   y %+.2f   z %+.2f  g" % acc)

    lv.timer_create(sample, 100, None)

    # Right: a text box for the keyboard, and a tap counter for touch.
    right = card(row, lv.SYMBOL.KEYBOARD + "  Input")
    ta = lv.textarea(right)
    ta.set_width(lv.pct(95))
    ta.set_height(140)
    ta.set_placeholder_text("Tab here, then type")
    taps = [0]
    tap_btn = lv.button(right)
    tap_btn.set_width(lv.pct(95))
    tap_lbl = lv.label(tap_btn)
    tap_lbl.set_text("Tap me")
    tap_lbl.center()

    def on_tap(e):
        taps[0] += 1
        tap_lbl.set_text("Tapped %d" % taps[0])

    tap_btn.add_event_cb(on_tap, lv.EVENT.CLICKED, None)

    sw = lv.switch(right)

    def on_switch(e):
        on = sw.has_state(lv.STATE.CHECKED)
        try:
            tab5.keyboard_leds((0, 0, 32) if on else (0, 0, 0), (0, 0, 32) if on else (0, 0, 0))
        except Exception:
            pass

    sw.add_event_cb(on_switch, lv.EVENT.VALUE_CHANGED, None)
    lv.label(right).set_text("Keyboard lights")

    # Start on the slider, so the keyboard does something straight away.
    lv.group_focus_obj(light)

    ui.run()
    display.close()


main()
