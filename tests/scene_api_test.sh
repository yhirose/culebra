#!/usr/bin/env bash
# Name every Scene method once, on both engines, and assert the two runs agree.
#
# Usage: tests/scene_api_test.sh <culebra binary>
#
# Scene has no headless mode, so this needs a display (CI runs it under
# xvfb-run; locally a small window opens for a moment). What it checks is the
# API surface, not the picture: that each method binds, that its arguments are
# marshalled the same way by the VM and the JIT, that the handle-typed
# arguments reject the wrong handle, and that the answers a display-less input
# state gives are the deterministic ones. Rendering is
# misc/aot_axes/probe_scene_window.sh's job.
set -u
CULEBRA="${1:?usage: scene_api_test.sh <culebra binary>}"
[ "${CULEBRA#/}" = "$CULEBRA" ] && CULEBRA="$PWD/$CULEBRA"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# A TTF the tree already carries (the MNIST demo's UI font), for the font path.
TTF="$ROOT/examples/tensor/mnist/assets/Inter-SemiBold-subset.ttf"
# Under TMPDIR: macOS's mktemp otherwise picks /var/folders, which a sandbox
# may not let us write.
OUT=$(mktemp -d "${TMPDIR:-/tmp}/scene-api.XXXXXX")
trap 'rm -rf "$OUT"' EXIT
cd "$OUT"

cat > scene_api.cul <<'EOF'
# before there is a window
println("screen scale>0 {Scene.View.screen_scale() > 0.0} room {Scene.View.screen_width() >= 160 && Scene.View.screen_height() >= 120}")
let view = Scene.View.new(160, 120, "scene api")
println("gpu {view.gpu().split(', ', 2).all(|s| !s.empty())}")
view.target_fps(60)
view.background(20, 24, 30)
view.sky(120, 160, 210, 190, 205, 225)
view.sun(0.5, -0.8, -0.3, 1.2, 255, 245, 230)
view.ambient(0.4, 180, 200, 220)
view.fog(50.0, 400.0, 190, 205, 225)
view.height_fog(0.0001, 0.001, 190, 205, 225)

# --- textures: generated, and drawn by the 2D calls ---
let checks = view.checker(64, 4, 200, 200, 200, 40, 40, 40)
let grain = view.grain(32, 90, 100, 80, 40)
let painted = view.canvas(32, 32)
view.rect(0.0, 0.0, 16.0, 16.0, 255, 0, 0)
view.circle(24.0, 24.0, 6.0, 0, 0, 255)
view.line(0.0, 31.0, 31.0, 0.0, 2.0, 0, 255, 0)
view.text("x", 2.0, 2.0, 8, 0, 0, 0)
view.canvas_end()
println("checker {checks.width()}x{checks.height()} grain {grain.width()} canvas {painted.width()}x{painted.height()}")
# a size no image holds is refused before raylib counts it in int
fn size_err(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
let big_checker = size_err(fn () {
  view.checker(1 << 16, 4, 0, 0, 0, 255, 255, 255)
})
let big_grain = size_err(fn () {
  view.grain(1 << 16, 90, 100, 80, 40)
})
let big_target = size_err(fn () {
  view.render_target(1 << 16, 1 << 16)
})
let neg_canvas = size_err(fn () {
  view.canvas(-1, 8)
})
println("sizes: {big_checker} | {big_grain} | {big_target} | {neg_canvas}")

# --- materials: fluent handles, a texture by handle or nil ---
let gold = view.add_material().rgb(230, 180, 60).pbr(0.9, 0.3)
let livery = view.add_material().texture(painted)
let bare = view.add_material().texture(checks).texture(nil)

# --- scene graph ---
let box = view.add_box(2.0, 2.0, 2.0).material(gold)
let ball = view.add_sphere(0.5).move(3.0, 0.5, 0.0).material(livery)
view.add_cylinder(0.3, 1.0).move(-3.0, 0.5, 0.0).material(bare).tint(200, 60, 60)
view.add_plane(20.0, 20.0).move(0.0, -1.0, 0.0).material(view.add_material().texture(grain))
let root = view.add_node().move(0.0, 3.0, 0.0)
let child = root.add_box(0.5, 0.5, 0.5).yaw(0.3).pitch(0.1).roll(0.2).spin(0.0, 1.0, 0.0, 0.5)
child.scale(1.0).scale3(1.0, 2.0, 1.0).name("child").hide()
child.show()
root.add_sphere(0.2).add_cylinder(0.1, 0.1).add_plane(1.0, 1.0)
let mesh = view.add_mesh()
mesh.vertex(-1.0, 0.0, -1.0, 0.0, 1.0, 0.0)
mesh.vertex(1.0, 0.0, -1.0, 0.0, 1.0, 0.0)
mesh.color(255, 128, 0).vertex_uv(1.0, 0.0, 1.0, 0.0, 1.0, 0.0, 1.0, 1.0)
mesh.tri(0, 1, 2)
mesh.build()
root.add_mesh().tri(0, 0, 0)   # nothing pushed: build is a no-op, never an error
println("ball {ball.x()} {ball.y()} {ball.z()}")

# --- a 3D frame with an overlay, then a 2D-only frame ---
view.camera(4.0, 3.0, 5.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 55.0)
view.render_3d()
view.alpha(128)
view.text("hud", 4.0, 4.0, 10, 255, 255, 255)
view.rect(4.0, 20.0, 40.0, 8.0, 0, 0, 0)
view.alpha(255)
view.present()
view.begin_2d()
view.rect(0.0, 0.0, 160.0, 120.0, 30, 30, 30)
view.present()
println("frame {view.width()}x{view.height()} dt>=0 {view.dt() >= 0.0}")

# --- the window: a resize is drawn at the new size, not stretched from the old ---
view.title("scene api (resized)")
view.resizable(true)
view.size(320, 240)
view.render_3d()
view.present()   # the resize is noticed here at the latest (the event pump)
view.render_3d()
view.screenshot("scene_api_resized.png")   # a frame at the new size
view.present()
let r1 = view.resized()   # the edge is per frame; a Bool either way
view.set_clipboard("scene")
let clip = view.clipboard()
println("window {view.width()}x{view.height()} density>=1 {view.display_density() >= 1.0} fps>=0 {view.fps() >= 0} time>0 {view.time() > 0.0} resized {r1 == true || r1 == false} clipboard '{clip}'")

# --- the 2D layer: a font, shapes, sprites, a clip, paths ---
let ttf = Sys.argv[0]
let digits = view.font(ttf, 24, "0123456789:.")
let same = view.font_bytes(FS.read(ttf), 24, "0123456789:.")
println("font {digits.size()} glyphs {digits.glyphs()} bytes-form {same.size()} {same.glyphs()}")
# where the baseline falls and how tall the em is: at the size loaded, drawn at
# twice it, and the built-in font's (drawn at no less than 10); a flat-footed
# 1 ends its ink on the baseline
let one = Scene.Image.new(32, 32).fill(0, 0, 0).text("1", 0, 0, 24, 255, 255, 255, 255, same)
mut one_end = 0
for y in 0..32 {
  for x in 0..32 {
    one_end = y + 1 if ((one.get(x, y) >> 24) & 255) > 128
  }
}
println("font metrics: baseline {view.text_baseline(24, same)} em {view.text_em(24, same):.3f} ink {one_end} | at 48 {view.text_baseline(48, digits)} {view.text_em(48, digits):.3f} | built-in 20 {view.text_baseline(20)} {view.text_em(20)} | built-in 5 {view.text_baseline(5)} {view.text_em(5)}")
# an atlas past what raylib counts in int is refused before a glyph is drawn
let big_font = size_err(fn () {
  view.font(ttf, 100000, "0123456789:.")
})
let many_glyphs = size_err(fn () {
  view.font_bytes(FS.read(ttf), 1024)
})
println("font sizes: {big_font} | {many_glyphs}")
# raylib renders text into an image of its own, sized by the text and `size`
let big_text = try {
  Scene.Image.new(16, 16).text("7", 0, 0, 1000000, 255, 255, 255, 255, digits)
  'accepted'
} catch e {
  "{e.kind} {e.message.starts_with('img.text: ')} {e.message.ends_with(' is too large')}"
}
println("image text too large: {big_text}")
let stamped = Scene.Image.new(16, 16).fill(0, 0, 0).text("7", 4, 2, 12, 255, 255, 255, 255, digits)
println("image text with a font drew: {stamped.get(8, 8) != stamped.get(0, 0) || stamped.get(7, 6) != stamped.get(0, 0) || stamped.get(9, 9) != stamped.get(0, 0)}")
let w20 = view.text_width("01:23.456", 20, digits)
let w40 = view.text_width("01:23.456", 40, digits)
let wdef = view.text_width("01:23.456", 20)
let h20 = view.text_height("01:23.456", 20, digits)
println("text_width grows {w40 > w20 && w20 > 0.0} default {wdef > 0.0} height {h20 > 0.0}")
view.begin_2d()
view.rect_round(20.0, 20.0, 280.0, 200.0, 0.3, 200, 200, 210)
view.rect_line(20.0, 20.0, 280.0, 200.0, 2.0, 0, 0, 0)
view.rect_round_line(30.0, 30.0, 100.0, 40.0, 0.5, 2.0, 255, 0, 0)
view.rect_gradient(140.0, 30.0, 100.0, 40.0, 255, 0, 0, 0, 0, 255)
view.rect_gradient(140.0, 80.0, 100.0, 40.0, 255, 0, 0, 0, 0, 255, true)
view.circle_line(60.0, 120.0, 20.0, 0, 0, 0)
view.circle_gradient(60.0, 120.0, 15.0, 255, 255, 0, 255, 0, 0)
view.ring(200.0, 150.0, 20.0, 30.0, 0.0, 270.0, 0, 120, 0)
view.triangle(30.0, 200.0, 60.0, 160.0, 90.0, 200.0, 0, 0, 255)     # one winding
view.triangle(100.0, 160.0, 130.0, 200.0, 160.0, 160.0, 0, 0, 255)  # the other
view.poly(250.0, 60.0, 6, 20.0, 30.0, 120, 0, 120)
view.text("01:23.456", 30.0, 90.0, 24, 0, 0, 0, digits)
view.text("01:23.456", 30.0, 120.0, 24, 0, 0, 0, digits, 2.0, 15.0)
view.text("plain", 200.0, 200.0, 10, 0, 0, 0)
view.sprite(checks, 240.0, 100.0, 40.0, 40.0)
view.sprite(checks, 280.0, 150.0, 30.0, 30.0, 45.0, 15.0, 15.0, 255, 128, 128)
view.sprite_rec(painted, 0.0, 0.0, 16.0, 16.0, 200.0, 110.0, 32.0, 32.0)
let baked = Scene.Image.new(16, 16).fill(0, 200, 0).text("7", 4, 2, 12, 0, 0, 0, 255, digits)
let up = view.texture(baked, false, false).filter("point").wrap("clamp")
view.sprite(up, 300.0, 200.0, 16.0, 16.0)
let frompng = view.texture_png(baked.to_png())
view.sprite(frompng, 300.0, 220.0, 16.0, 16.0)
view.clip(0.0, 0.0, 50.0, 50.0)
view.rect(0.0, 0.0, 320.0, 240.0, 255, 0, 255)   # only the clipped corner shows
view.clip_end()
view.path_begin()
view.path_to(160.0, 210.0)
view.path_to(180.0, 230.0)
view.path_to(200.0, 210.0)
view.path_to(180.0, 190.0)
view.path_close()
view.path_fill(0, 200, 200)
view.path_stroke(1.0, 0, 0, 0)
view.path_begin()
for i in 0..6 {
  view.path_to(20.0 + i * 50.0, 230.0 - (i % 2) * 6.0)
  view.path_to(20.0 + i * 50.0, 236.0 - (i % 2) * 6.0)
}
view.path_strip(200, 120, 0)
view.path_begin()
for i in 0..6 { view.path_to(20.0 + i * 50.0, 5.0 + (i % 2) * 10.0) }
view.path_spline(2.0, 0, 0, 0)
view.screenshot("scene_api_2d.png")
view.present()
# the 2D fills draw whichever way their vertices go round
view.begin_2d()
view.rect(0.0, 0.0, view.width(), view.height(), 0, 0, 0)
view.triangle(10.0, 50.0, 30.0, 10.0, 50.0, 50.0, 255, 255, 255)
view.triangle(60.0, 10.0, 80.0, 50.0, 100.0, 10.0, 255, 255, 255)
for corners in [
  [(10.0, 60.0), (40.0, 60.0), (40.0, 90.0), (10.0, 90.0)],
  [(60.0, 60.0), (60.0, 90.0), (90.0, 90.0), (90.0, 60.0)],
] {
  view.path_begin()
  for (x, y) in corners { view.path_to(x, y) }
  view.path_fill(255, 255, 255)
}
view.path_begin()
for x in [10.0, 50.0, 90.0] {
  view.path_to(x, 100.0)
  view.path_to(x, 115.0)
}
view.path_strip(255, 255, 255)
view.screenshot("scene_api_fills.png")
view.present()
let fills = Scene.Image.from_png(FS.read("scene_api_fills.png"))
let dots = fills.width() / view.width()  # a HiDPI framebuffer's pixels a point
let inside = [(30, 40), (80, 20), (25, 75), (75, 75), (30, 108), (70, 108)]
fn fill_at(x, y) { fills.get(to_long(x * dots), to_long(y * dots)) >> 24 }
println("fills drawn: {inside.map(|(x, y)| fill_at(x, y) == 255)}")
# A slanted edge takes values between the shape's and the ground's, where the
# display has four samples a pixel. Every Mac's has; Xvfb's has not, and there
# the window opens without.
let on_mac = FS.exists("/System/Library/CoreServices")
let edge = (12..28).flat_map(|y| (10..50).map(|x| fill_at(x, y)))
println("2D edges smoothed on the Mac: {!on_mac || edge.any(|v| v > 0 && v < 255)}")
let nofont = try {
  view.font("no/such/font.ttf", 12)
  "accepted"
} catch e {
  e.kind
}
let nobytes = try {
  view.font_bytes("", 12)
  "accepted"
} catch e {
  e.kind
}
println("missing font: {nofont} | no bytes: {nobytes}")

# --- culling that changes nothing visible ---
# Before the fullscreen toggle below: leaving fullscreen is asynchronous under
# a compositor, and a shot taken while it lands is at the wrong size.
view.add_box(1.0, 1.0, 1.0).move(1000.0, 0.0, 0.0)   # off screen: culled, or drawn to nothing
let bumps = Scene.Image.new(8, 8).fill(128, 128, 128).noise(1, 2.0, 255).to_normal(2.0)
let bumpy = view.add_material().rgb(180, 180, 180).normal_map(view.texture(bumps), 1.0)
view.add_box(1.0, 1.0, 1.0).move(-3.0, 2.0, 0.0).material(bumpy)
view.camera(4.0, 3.0, 5.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 55.0)
view.culling(true)
view.render_3d()
view.screenshot("cull_on.png")
view.present()
view.culling(false)
view.render_3d()
view.screenshot("cull_off.png")
view.present()
view.culling(true)
println("culling invisible: {FS.read("cull_on.png") == FS.read("cull_off.png")}")

view.supersample(1)
view.clip_planes(0.5, 500.0)
view.render_3d()
view.present()
view.fullscreen(true)
let fs = view.is_fullscreen()
view.render_3d()
view.present()
view.fullscreen(false)
view.vsync(true)
view.cursor(false)
view.cursor(true)
view.mouse_capture(true)
view.mouse_capture(false)
println("fullscreen-was {fs == true || fs == false}")
let mx = view.mouse_x()
let mwheel = view.mouse_wheel()
# On a real display dx is wherever the pointer happened to be; only Xvfb pins it.
let mdx = view.mouse_dx()
println("mouse {mx >= 0.0 || mx < 0.0} dx {mdx >= 0.0 || mdx < 0.0} wheel {mwheel} {view.mouse("left")} {view.mouse_pressed("right")} {view.mouse("wheel")}")

# --- the graph as data ---
let tree = view.add_node().move(1.0, 2.0, 3.0).name("tree")
let leaf = tree.add_box(0.2, 0.2, 0.2).move(1.0, 0.0, 0.0).name("leaf")
leaf.add_sphere(0.1).name("fruit")
println("graph {tree.child_count()} {tree.child_at(0).world_x()} {view.find("fruit").world_z()} {view.has("leaf")} {tree.has("nope")} {leaf.vertex_count()} {mesh.vertex_count()}")
let missing = try {
  view.find("nope")
  "accepted"
} catch e {
  e.kind
}
let oob = try {
  tree.child_at(5)
  "accepted"
} catch e {
  e.kind
}
println("find/child_at errors: {missing} {oob}")
# the sphere culling takes of a node: its shape's, or what cull_radius gave it
let own = "{tree.bound_radius()} {leaf.bound_radius():.4f} {view.find("fruit").bound_radius()}"
leaf.quat(0.0, 0.7071, 0.0, 0.7071).billboard().billboard(false).cull_radius(2.0).culling(false).culling(true)
println("bounds {own} {leaf.bound_radius()} {leaf.cull_radius(0.0).bound_radius():.4f}")
leaf.remove()
println("removed {tree.child_count()} {view.has("fruit")}")
view.remove(tree)
println("root removed {view.has("tree")}")

# --- input: nothing is pressed on a machine nobody is touching ---
let k1 = view.key("escape")
let k2 = view.key_pressed("a")
let k3 = view.key_released(" ")
let k4 = view.key("nosuchkey")
let k5 = view.key_pressed("shift")
println("keys {k1} {k2} {k3} {k4} {k5}")
# typed text: none while text input is off, as the window opens; none typed
# while it is on, the same answer asked twice in a frame; on twice and off
# again both bind
let t1 = view.typed()
view.text_input(true)
view.text_input(true)
view.begin_2d()
view.present()
let t2 = view.typed()
let t3 = view.typed()
view.text_input(false)
println("typed '{t1}' '{t2}' '{t3}' '{view.typed()}'")
let p1 = view.pad_available()
let p2 = view.pad("a")
let p3 = view.pad_pressed("start", 1)
let p4 = view.pad_axis("lx")
let p5 = view.pad_axis("bogus", 2)
println("pad {p1} {p2} {p3} {p4} {p5} '{view.pad_name()}'")
# a device past the last one reads as nothing, whatever is plugged in
let j1 = view.joy_axis(0, 99)
let j2 = view.joy(0, 99)
let j3 = view.joy_hat(0, 99)
let j4 = view.joy_axes(99) + view.joy_buttons(99) + view.joy_hats(99)
let j5 = view.joy_count() >= 0
println("joy {j1} {j2} {j3} {j4} {j5} '{view.joy_name(99)}' '{view.joy_guid(99)}'")
view.rumble(0.5, 0.5, 0.1)
view.rumble(0.5, 0.5, 0.1, 1)

# --- the exit is quit(), not Esc ---
let c0 = view.closing()
view.quit()
let c1 = view.closing()
println("closing {c0} -> {c1}")

# --- a relative screenshot path means the working directory ---
view.begin_2d()
view.screenshot("scene_api.png")
view.present()
println("screenshot {FS.exists("scene_api.png")}")

# --- the handle types are the contract ---
let wrong = try {
  view.add_material().texture(gold)
  "accepted"
} catch e {
  e.kind
}
println("texture(material): {wrong}")
let wrong2 = try {
  view.add_box(1.0, 1.0, 1.0).material(checks)
  "accepted"
} catch e {
  e.kind
}
println("material(texture): {wrong2}")
let stale = view.checker(8, 2, 0, 0, 0, 255, 255, 255)
stale.drop()
let dropped = try {
  view.add_material().texture(stale)
  "accepted"
} catch e {
  e.kind
}
println("texture(dropped): {dropped}")
view.canvas(8, 8)
let nested = try {
  view.canvas(8, 8)
  "accepted"
} catch e {
  e.kind
}
view.canvas_end()
println("nested canvas: {nested}")
view.drop()

# The frame drawn after the resize has content at the new size (read back
# through Canvas's headless framebuffer, as the render probe does).
Canvas.init(320, 240)
let shot = Canvas.Sprite.from_png(FS.read("scene_api_resized.png"))
shot.draw(0, 0)
println("resized frame drew: {Canvas.get_pixel(160, 120) != Canvas.get_pixel(2, 2)}")
Canvas.clear(Canvas.rgba(0, 0, 0))
let flat = Canvas.Sprite.from_png(FS.read("scene_api_2d.png"))
flat.draw(0, 0)
println("2d frame drew: {Canvas.get_pixel(160, 120) != Canvas.get_pixel(315, 235)}")
println("clip cut: {Canvas.get_pixel(45, 45) != Canvas.get_pixel(60, 60)}")
EOF

# Transparency and draw order, judged by pixels: a red opaque plate behind two
# half-transparent plates (blue, green) that overlap each other. Three frames:
# the plates hidden, shown, and with the green one's order pulled ahead.
cat > scene_alpha.cul <<'EOF'
let view = Scene.View.new(200, 150, "scene alpha")
view.background(20, 24, 30)
view.sun(0.0, -1.0, -0.3, 1.0, 255, 255, 255)
view.ambient(0.6, 255, 255, 255)
let red = view.add_material().rgb(255, 0, 0).unlit()
let blue = view.add_material().rgb(0, 0, 255).unlit().opacity(128)
let green = view.add_material().rgb(0, 255, 0).unlit().opacity(128)
# every other knob, on a plate off to the side, so each binding runs
let odd = view.add_material().rgb(255, 255, 0).blend("add").depth_write(false).depth_test(true).double_sided()
odd.cutout(0.5).alpha_to_coverage().emissive(255, 128, 0, 0.5).fog(false).casts_shadow(false).uv(2.0, 2.0, 0.25, 0.0).blend("nosuch")
  .detail(view.texture(Scene.Image.new(4, 4).fill(128, 128, 128)), 4.0, 4.0, strength: 0.3, masked: true)
let back = view.add_box(6.0, 6.0, 0.2).material(red)
let plate_b = view.add_box(2.0, 2.0, 0.2).move(0.0, 0.0, 2.0).material(blue)
let plate_g = view.add_box(2.0, 2.0, 0.2).move(0.5, 0.0, 2.0).material(green)
view.add_box(1.0, 1.0, 0.2).move(-4.5, 0.0, 2.0).material(odd).opacity(200)
view.camera(0.0, 0.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
fn shot(path) {
  view.render_3d()
  view.screenshot(path)
  view.present()
}
plate_b.hide()
plate_g.hide()
shot("alpha_opaque.png")
plate_b.show()
plate_g.show()
shot("alpha_blend.png")
plate_g.order(-1)
shot("alpha_order.png")
view.drop()

Canvas.init(200, 150)
fn px(path, x, y) {
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
  Canvas.get_pixel(x, y)
}
fn red_of(v) { v & 255 }
fn blue_of(v) { (v >> 16) & 255 }
let o = px("alpha_opaque.png", 100, 75)
let bl = px("alpha_blend.png", 100, 75)
println("blended: {red_of(bl) < red_of(o) && blue_of(bl) > blue_of(o)}")
println("depth kept: {px("alpha_opaque.png", 140, 75) == px("alpha_blend.png", 140, 75)}")
println("order matters: {px("alpha_blend.png", 105, 75) != px("alpha_order.png", 105, 75)}")
println("background untouched: {px("alpha_opaque.png", 5, 5) == px("alpha_order.png", 5, 5)}")
EOF

# Per-vertex colour, judged by pixels: one quad pushed three ways. No colour
# at all (white, as before), red on the left edge to blue on the right (unlit),
# and white until color() is called then blue on the right (lit, under a sun).
cat > scene_vcolor.cul <<'EOF'
let view = Scene.View.new(200, 150, "scene vertex color")
view.background(20, 24, 30)
view.sun(0.0, 0.0, -1.0, 1.0, 255, 255, 255)
view.ambient(0.5, 255, 255, 255)
let flat = view.add_material().unlit().double_sided()
let lit = view.add_material().double_sided()
view.camera(0.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
# The left edge is pushed first, then the right (the colour is sticky).
fn quad(node, left, right) {
  left(node)
  node.vertex(-1.5, -1.0, 0.0, 0.0, 0.0, 1.0)
  node.vertex(-1.5, 1.0, 0.0, 0.0, 0.0, 1.0)
  right(node)
  node.vertex(1.5, -1.0, 0.0, 0.0, 0.0, 1.0)
  node.vertex(1.5, 1.0, 0.0, 0.0, 0.0, 1.0)
  node.tri(0, 2, 3).tri(0, 3, 1).build()
}
let plain = view.add_mesh().material(flat)
quad(plain, |n| n, |n| n)
let ramp = view.add_mesh().material(flat)
quad(ramp, |n| n.color(255, 0, 0), |n| n.color(0, 0, 255))
let late = view.add_mesh().material(lit)
quad(late, |n| n, |n| n.color(0, 0, 255))
fn shot(node, path) {
  plain.hide()
  ramp.hide()
  late.hide()
  node.show()
  view.render_3d()
  view.screenshot(path)
  view.present()
}
shot(plain, "vc_plain.png")
shot(ramp, "vc_ramp.png")
shot(late, "vc_late.png")
view.drop()

Canvas.init(200, 150)
fn px(path, x, y) {
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
  Canvas.get_pixel(x, y)
}
fn r_of(v) { v & 255 }
fn g_of(v) { (v >> 8) & 255 }
fn b_of(v) { (v >> 16) & 255 }
let p_l = px("vc_plain.png", 45, 75)
let p_r = px("vc_plain.png", 155, 75)
println("uncoloured stays white: {r_of(p_l) > 200 && r_of(p_l) == g_of(p_l) && g_of(p_l) == b_of(p_l) && p_l == p_r}")
let l = px("vc_ramp.png", 45, 75)
let m = px("vc_ramp.png", 100, 75)
let r = px("vc_ramp.png", 155, 75)
println("corners take their colour: {r_of(l) > 200 && b_of(l) < 60 && b_of(r) > 200 && r_of(r) < 60}")
println("centre is the blend: {r_of(m) > 80 && b_of(m) > 80 && g_of(m) < 40}")
let ll = px("vc_late.png", 45, 75)
let lr = px("vc_late.png", 155, 75)
println("lit, white then blue: {r_of(ll) > 60 && b_of(ll) > 60 && r_of(lr) < 30 && b_of(lr) > 60}")
EOF

# A second camera into a texture, and the one flip model behind render targets
# and canvases: a beacon only camera B sees lands in the top half of the target
# when drawn as a sprite (upright), a canvas painted red-over-blue reads red on
# top as a sprite, uv(-1, …) on a plate mirrors what the plain plate shows, and
# an image reads red-over-blue on a box, a sphere and a cylinder alike.
cat > scene_mirror.cul <<'EOF'
let view = Scene.View.new(320, 240, "scene mirror")
view.background(20, 24, 30)
view.ambient(1.0, 255, 255, 255)
let magenta = view.add_material().rgb(255, 0, 255).unlit()
# behind camera A (which looks down -z from z = 10), above camera B's aim
view.add_box(1.0, 1.0, 1.0).move(0.0, 3.0, 20.0).material(magenta)
let target = view.render_target(64, 32)
view.render_to(target, 0.0, 1.0, 10.0, 0.0, 1.0, 20.0, 0.0, 1.0, 0.0, 60.0)
let painted = view.canvas(32, 32)
view.rect(0.0, 0.0, 32.0, 16.0, 255, 0, 0)
view.rect(0.0, 16.0, 32.0, 16.0, 0, 0, 255)
view.canvas_end()
let split = view.canvas(32, 32)
view.rect(0.0, 0.0, 16.0, 32.0, 255, 0, 0)
view.rect(16.0, 0.0, 16.0, 32.0, 0, 0, 255)
view.canvas_end()
let plain = view.add_material().texture(split).unlit()
let mirrored = view.add_material().texture(split).unlit().uv(-1.0, 1.0, 1.0, 0.0)
view.add_box(4.0, 2.0, 0.1).move(-2.5, 0.0, 0.0).material(plain)
view.add_box(4.0, 2.0, 0.1).move(2.5, 0.0, 0.0).material(mirrored)
view.camera(0.0, 0.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
view.render_3d()
view.screenshot("mirror_plates.png")
view.present()
view.begin_2d()
view.sprite(target, 0.0, 0.0, 64.0, 32.0)
view.sprite(painted, 100.0, 0.0, 32.0, 32.0)
view.screenshot("mirror_sprites.png")
view.present()
# the same red-over-blue as an image on each primitive, above the plates
let split_img = Scene.Image.new(32, 32).rect(0, 0, 32, 16, 255, 0, 0).rect(0, 16, 32, 16, 0, 0, 255)
let on_shape = view.add_material().texture(view.texture(split_img)).unlit()
view.add_box(1.6, 1.6, 0.2).move(-3.0, 2.6, 0.0).material(on_shape)
view.add_sphere(0.8).move(0.0, 2.6, 0.0).material(on_shape)
view.add_cylinder(0.6, 1.6).move(3.0, 2.6, 0.0).material(on_shape)
view.render_3d()
view.screenshot("mirror_shapes.png")
view.present()
view.drop()

Canvas.init(320, 240)
fn load(path) {
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
}
fn red_of(v) { v & 255 }
fn green_of(v) { (v >> 8) & 255 }
fn blue_of(v) { (v >> 16) & 255 }
fn is_magenta(v) { red_of(v) > 150 && blue_of(v) > 150 && green_of(v) < 100 }
fn is_red(v) { red_of(v) > 150 && blue_of(v) < 100 }
fn is_blue(v) { blue_of(v) > 150 && red_of(v) < 100 }
load("mirror_sprites.png")
mut top = 0
mut bottom = 0
for y in 0..32 {
  for x in 0..64 {
    if is_magenta(Canvas.get_pixel(x, y)) {
      if y < 16 { top += 1 } else { bottom += 1 }
    }
  }
}
println("beacon in the target: {top > 0} upright: {bottom == 0}")
println("canvas upright as a sprite: {is_red(Canvas.get_pixel(116, 4)) && is_blue(Canvas.get_pixel(116, 28))}")
load("mirror_plates.png")
let a_left = Canvas.get_pixel(60, 120)
let a_right = Canvas.get_pixel(130, 120)
let b_left = Canvas.get_pixel(190, 120)
let b_right = Canvas.get_pixel(260, 120)
println("plain plate split: {is_red(a_left) != is_red(a_right)}")
println("mirrored plate swaps: {is_red(a_left) == is_red(b_right) && is_red(a_right) == is_red(b_left)}")
load("mirror_shapes.png")
fn red_over_blue(x) { is_red(Canvas.get_pixel(x, 43)) && is_blue(Canvas.get_pixel(x, 63)) }
println("image upright on a box: {red_over_blue(83)} sphere: {red_over_blue(160)} cylinder: {red_over_blue(237)}")
EOF

# Colour grading and the post knobs: the same red box through no LUT, an
# identity LUT (must match) and a red/green-swapping LUT (must swap), then with
# every knob turned and with the post pass off. A 16-slice LUT quantizes to
# about 8 per channel, so the identity tolerance leaves room for that.
cat > scene_lut.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene lut")
view.background(20, 24, 30)
view.ambient(1.0, 255, 255, 255)
let red = view.add_material().rgb(255, 0, 0).unlit()
view.add_box(3.0, 3.0, 3.0).material(red)
view.camera(0.0, 0.0, 8.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
fn lut_image(swap) {
  let n = 16
  let img = Scene.Image.new(n * n, n)
  for b in 0..n {
    for g in 0..n {
      for r in 0..n {
        let rv = r * 255 / (n - 1)
        let gv = g * 255 / (n - 1)
        let bv = b * 255 / (n - 1)
        if swap {
          img.pixel(b * n + r, g, gv, rv, bv)
        } else {
          img.pixel(b * n + r, g, rv, gv, bv)
        }
      }
    }
  }
  img
}
let identity = view.texture(lut_image(false), false, false).filter("point").wrap("clamp")
let swapped = view.texture(lut_image(true), false, false).filter("point").wrap("clamp")
fn shot(path) {
  view.render_3d()
  view.screenshot(path)
  view.present()
}
shot("lut_none.png")
view.lut(identity)
shot("lut_identity.png")
view.lut(swapped)
shot("lut_swap.png")
view.lut(nil)
view.exposure(2.0)
view.saturation(1.5)
view.bloom(0.5, 2.0)
view.dof(0.5, 2.0)
view.ssao(0.3, 2.0)
view.vignette(0.5)
shot("lut_knobs.png")
view.post_process(false)
shot("lut_nopost.png")
view.drop()

Canvas.init(160, 120)
fn px(path) {
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
  Canvas.get_pixel(80, 60)
}
fn red_of(v) { v & 255 }
fn green_of(v) { (v >> 8) & 255 }
fn blue_of(v) { (v >> 16) & 255 }
fn close(a, b) { Math.abs(a - b) <= 12 }
let none = px("lut_none.png")
let ident = px("lut_identity.png")
let sw = px("lut_swap.png")
let knobs = px("lut_knobs.png")
let nopost = px("lut_nopost.png")
println("identity lut matches: {close(red_of(none), red_of(ident)) && close(green_of(none), green_of(ident)) && close(blue_of(none), blue_of(ident))}")
println("swap lut swaps: {close(red_of(sw), green_of(none)) && close(green_of(sw), red_of(none))}")
println("knobs change the frame: {knobs != none}")
println("post off still draws: {red_of(nopost) > 150 && green_of(nopost) < 60}")
EOF

# A graded sprite (render_to's picture has no post pass): an identity LUT leaves
# a frame of 8 x 6 texels alone, a constant one sets its colour and lut_amount
# blends it, the vignette darkens a corner and not the centre, and the grain is
# one grey value per texel (each a 20 x 20 block here) that the seed alone picks.
# A HUD rect drawn after it in the same frame keeps its own colour.
cat > scene_grade.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene sprite grade")
view.background(0, 0, 0)
# A frame of 8 x 6 texels, each drawn as a 20 x 20 block of window pixels.
# Its colours sit on a 16-slice LUT's grid (multiples of 17), so the identity
# LUT returns them whatever the LUT's filter.
let img = Scene.Image.new(8, 6)
for y in 0..6 {
  for x in 0..8 {
    img.pixel(x, y, 17 * (x + 3), 17 * (y + 5), 153)
  }
}
let frame = view.texture(img, false, false).filter("point").wrap("clamp")
fn lut_of(cell) {
  let n = 16
  let lut = Scene.Image.new(n * n, n)
  for b in 0..n {
    for g in 0..n {
      for r in 0..n {
        let c = cell(r * 17, g * 17, b * 17)
        lut.pixel(b * n + r, g, c[0], c[1], c[2])
      }
    }
  }
  view.texture(lut, false, false).filter("bilinear").wrap("clamp")
}
let identity = lut_of(|r, g, b| [r, g, b])
let constant = lut_of(|r, g, b| [10, 200, 30])
fn shot(path, draw) {
  view.begin_2d()
  draw()
  view.screenshot(path)
  view.present()
}
shot("plain.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0) })
shot("identity.png", fn () {
  view.sprite(frame, 0.0, 0.0, 160.0, 120.0, lut: identity, lut_amount: 1.0, vignette: 0.0, grain: 0.0)
})
shot("constant.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, lut: constant) })
shot("half.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, lut: constant, lut_amount: 0.5) })
shot("vignette.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, vignette: 0.8) })
shot("grain1.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, grain: 0.1, seed: 1) })
shot("grain1b.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, grain: 0.1, seed: 1) })
shot("grain2.png", fn () { view.sprite(frame, 0.0, 0.0, 160.0, 120.0, grain: 0.1, seed: 2) })
shot("hud.png", fn () {
  view.sprite(frame, 0.0, 0.0, 160.0, 120.0, lut: constant, vignette: 0.8, grain: 0.1, seed: 3)
  view.rect(0.0, 0.0, 20.0, 20.0, 250, 10, 120)
})
view.drop()

Canvas.init(160, 120)
fn pixels(path) {
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
  mut out = []
  for y in 0..120 {
    for x in 0..160 { out.push(Canvas.get_pixel(x, y)) }
  }
  out
}
fn at(p, x, y) { p[y * 160 + x] }
fn ch(v, i) { (v >> (8 * i)) & 255 }
# Whether f(i) holds for every i in 0..n.
fn every(n, f) {
  for i in 0..n {
    if !f(i) { return false }
  }
  true
}
fn near(a, b, tol) { every(3, |i| Math.abs(ch(a, i) - ch(b, i)) <= tol) }
let plain = pixels("plain.png")
let ident = pixels("identity.png")
let cst = pixels("constant.png")
let half = pixels("half.png")
let vig = pixels("vignette.png")
let g1 = pixels("grain1.png")
let g1b = pixels("grain1b.png")
let g2 = pixels("grain2.png")
let hud = pixels("hud.png")
let n = 160 * 120
println("identity lut leaves the frame: {every(n, |i| near(ident[i], plain[i], 1))}")
let want = 10 | (200 << 8) | (30 << 16)
println("constant lut sets the colour: {near(at(cst, 80, 60), want, 1) && near(at(cst, 3, 117), want, 1)}")
let mid = at(plain, 80, 60)
println("amount blends halfway: {every(3, |i| Math.abs(ch(at(half, 80, 60), i) - (ch(mid, i) + ch(want, i)) / 2) <= 2)}")
let corner = at(vig, 2, 2)
let corner0 = at(plain, 2, 2)
println("vignette darkens a corner: {every(3, |i| ch(corner, i) * 2 < ch(corner0, i))}")
println("vignette leaves the centre: {near(at(vig, 80, 60), mid, 1)}")
println("same seed same grain: {g1 == g1b}")
println("another seed another grain: {g1 != g2}")
println("one grain per texel: {every(n, |i| g1[i] == at(g1, (i % 160) - (i % 160) % 20, (i / 160) - (i / 160) % 20))}")
# The grain on the red channel of texel k, against the first texel's.
fn red_grain(k) { ch(at(g1, (k % 8) * 20, (k / 8) * 20), 0) - ch(at(plain, (k % 8) * 20, (k / 8) * 20), 0) }
mut varied = 0
for k in 1..48 {
  if red_grain(k) != red_grain(0) { varied += 1 }
}
println("grain varies over the texels: {varied > 24}")
fn grey(i) {
  let d0 = ch(g1[i], 0) - ch(plain[i], 0)
  let d1 = ch(g1[i], 1) - ch(plain[i], 1)
  let d2 = ch(g1[i], 2) - ch(plain[i], 2)
  Math.abs(d0 - d1) <= 1 && Math.abs(d1 - d2) <= 1
}
println("grain is the same on every channel: {every(n, grey)}")
println("the overlay after it keeps its colour: {near(at(hud, 1, 1), 250 | (10 << 8) | (120 << 16), 0)}")
EOF

# No sun() call: an unlit surface keeps its own colour. The default sun used to
# be stored unnormalised, which blew the reflection's sun disc up to infinity
# and, through mix(.., 0), blacked out a disc of the plane. A flat plane seen
# from behind-and-above sweeps the mirror direction through the sun's.
cat > scene_nosun.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene nosun")
view.background(20, 24, 30)
let magenta = view.add_material().rgb(255, 0, 255).unlit()
view.add_plane(4000.0, 4000.0).material(magenta)
view.camera(0.0, 40.0, -30.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 90.0)
view.render_3d()
view.screenshot("nosun.png")
view.present()
view.drop()
Canvas.init(160, 120)
Canvas.clear(Canvas.rgba(0, 0, 0))
Canvas.Sprite.from_png(FS.read("nosun.png")).draw(0, 0)
mut dark = 0
for y in 0..120 {
  for x in 0..160 {
    let v = Canvas.get_pixel(x, y)
    if (v & 255) < 150 || ((v >> 16) & 255) < 150 { dark += 1 }
  }
}
println("unlit pixels not magenta: {dark}")
EOF

# point_mipmap: one-texel black/white stripes on a ground plane seen to the
# horizon. Near the camera a texel is many pixels wide, so every pixel of the
# bottom row is pure black or white under point_mipmap (trilinear blends the
# edges); at the far row texels are sub-pixel, so point_mipmap averages them
# to grey while plain point still aliases to pure pixels. point_coverage keeps
# the near texels pure but for the one pixel at each edge, and averages far.
# point_majority keeps them pure too (a stripe's columns hold the bilinear
# weight as point picks them) and averages far as point_coverage does.
# Post pass off, so nothing blurs the rows.
# A cutout rendered into a target: a white plane whose texture's alpha is 0.7
# everywhere, cut at 0.5, so all of it is kept. It is opaque, so the target
# holds it white with alpha 1, and the target drawn over black stays white
# (an alpha of 0.7 would blend it to grey).
cat > scene_cutrt.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene cutrt")
view.background(0, 0, 0)
view.post_process(false)
let img = Scene.Image.new(4, 4).fill(255, 255, 255, 178)
let tex = view.texture(img, false, false).filter('bilinear')
let mat = view.add_material().texture(tex).unlit().cutout(0.5)
view.add_plane(8.0, 8.0).material(mat)
let target = view.render_target(160, 120)
view.render_to(target, 0.0, 6.93, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 60.0)
view.begin_2d()
view.sprite(target, 0.0, 0.0, 160.0, 120.0)
view.screenshot("cutrt.png")
view.present()
Canvas.init(160, 120)
Canvas.clear(Canvas.rgba(0, 0, 0))
Canvas.Sprite.from_png(FS.read("cutrt.png")).draw(0, 0)
let r = Canvas.get_pixel(80, 60) & 255
println("centre red {r}")
println("a kept cutout is opaque in a target: {r >= 250}")
EOF

# view.sun_shadows on a ground whose colour holds the sun's light
# (mat.baked_sun), seen from straight above in a target: a box in a sun 45
# degrees up on the left throws its shadow 4 m to the right. The maps are kept
# while nothing they hold changes, the same box twice in one place included,
# and drawn anew when a box moves.
cat > scene_sunsh.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene sunsh")
view.background(0, 0, 0)
view.post_process(false)
view.sun(1.0, -1.0, 0.0, 1.0, 255, 255, 255)
let ground = view.add_material().rgb(200, 200, 200).unlit().fog(false).casts_shadow(false)
view.add_plane(60.0, 60.0).material(ground)
let wall = view.add_material().rgb(0, 0, 255).unlit().fog(false)
let box = view.add_box(2.0, 4.0, 2.0).move(0.0, 2.0, 0.0).material(wall)
let target = view.render_target(160, 120)
Canvas.init(160, 120)
fn render() {
  view.render_to(target, 0.0, 20.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 60.0)
}
fn shot(name) {
  render()
  view.begin_2d()
  view.sprite(target, 0.0, 0.0, 160.0, 120.0)
  view.screenshot("sunsh_{name}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("sunsh_{name}.png")).draw(0, 0)
}
# the ground's red at (x, z) metres, some 5.2 pixels each
let red = |x, z| Canvas.get_pixel(to_long(80.0 + x * 5.196), to_long(60.0 + z * 5.196)) & 255
let near = |a, b| Math.abs(a - b) <= 3
let settle = || range(40).for_each(|_| render())
ground.baked_sun(0.4, 0.0, 0.5)
view.sun_shadows(100.0, 1024, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0)
shot('on')
println("the box's shade keeps the floor, the sun's side its colour: {near(red(3.0, 0.0), 80) && near(red(-3.0, 0.0), 200)}")
let drawn = view.shadow_triangles()
settle()
println("kept while nothing changes: {drawn > 0 && view.shadow_triangles() == drawn}")
box.move(0.0, 2.0, 6.0)
settle()
shot('moved')
println("the shadow follows its box: {near(red(3.0, 0.0), 200) && near(red(3.0, 6.0), 80)}")
let twin = view.add_box(2.0, 4.0, 2.0).move(0.0, 2.0, 6.0).material(wall)
settle()
let twice = view.shadow_triangles()
settle()
println("a box twice in one place is kept too: {view.shadow_triangles() == twice}")
view.remove(twin)
ground.baked_sun(0.4, 0.0, 0.5, deep: 0.2)
shot('deep')
println("deep darkens the shade alone: {near(red(3.0, 6.0), 40) && near(red(-3.0, 0.0), 200)}")
# (the ground is 20 m and more from the eye)
let reaching = |reach| view.sun_shadows(reach, 1024, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0)
reaching(24.5)
shot('fading')
let half = red(3.0, 6.0)
reaching(20.0)
shot('past')
println("the shade fades out before the reach's end: {half > 60 && half < 180} {near(red(3.0, 6.0), 200)}")
view.sun(0.0, 1.0, 0.0, 1.0, 255, 255, 255)
shot('pastdeep')
let own = near(red(3.0, 6.0), 200)
reaching(100.0)
shot('neardeep')
println("a surface's own shade is deep within it alone: {own} {near(red(3.0, 6.0), 100)}")
view.sun(1.0, -1.0, 0.0, 1.0, 255, 255, 255)
# a wall built again and again between two frames, as many triangles each time
let panel = view.add_mesh().material(wall)
fn raise(h) {
  for (y, z) in [(0.0, -1.0), (0.0, 1.0), (h, 1.0), (h, -1.0)] {
    panel.vertex(0.0, y, z, 1.0, 0.0, 0.0)
  }
  panel.tri(0, 1, 2)
  panel.tri(0, 2, 3)
  panel.build()
}
raise(4.0)
settle()
shot('raised')
let up = near(red(3.0, 0.0), 40)
raise(1.0)
raise(0.5)
settle()
shot('lowered')
println("a mesh built anew takes its shadow along: {up && near(red(3.0, 0.0), 200)}")
view.remove(panel)
wall.casts_shadow(false)
settle()
shot('none')
println("a surface that casts none has none: {near(red(3.0, 6.0), 200)}")
wall.casts_shadow(true)
view.sun_shadows(0.0, 1024, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0)
shot('off')
let back = near(red(3.0, 6.0), 200)
# deep and all, on ground turned from its sun
view.sun(0.0, 1.0, 0.0, 1.0, 255, 255, 255)
shot('offdeep')
println("reach 0 is off: {back && near(red(3.0, 6.0), 200)}")
# the sun a black ground mirrors, wide over it, is gone in the box's shadow
ground.rgb(0, 0, 0).reflect_sky(strength: 0.0, sun: 50.0)
view.sun(0.3, -1.0, 0.0, 1.0, 255, 255, 255)
view.sun_shadows(100.0, 1024, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0)
box.move(-7.0, 2.0, 0.0)
settle()
shot('glint')
println("no sun mirrored in the shadow: {red(-5.5, 0.0) < 20 && red(-5.5, 4.0) > 100}")
let refused = |f| try {
  f()
  'no'
} catch e {
  e.kind
}
fn shadows(reach, size) {
  view.sun_shadows(reach, size, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0)
}
println("a reach under 0, no texels: {refused(|| shadows(-1.0, 1024))} {refused(|| shadows(100.0, 0))}")
# a long wall in a sun askew to it, its maps' texels some 9 pixels: how far the
# shadow's edge, where a row is halfway between shade and sun, strays from a line
ground.rgb(200, 200, 200).reflect_sky(strength: 0.0).baked_sun(0.4, 0.0, 0.5)
box.show(false)
view.sun(1.0, -1.0, 0.3, 1.0, 255, 255, 255)
view.add_box(2.0, 4.0, 40.0).move(-3.0, 2.0, 0.0).material(wall)
shadows(100.0, 64)
settle()
shot('edge')
let level = |i, j| Canvas.get_pixel(i, j) & 255
let edge = iota(100).map(|k| {
  mut i = 70
  while i < 150 && level(i + 1, k + 10) < 140 {
    i += 1
  }
  let (a, b) = (level(i, k + 10), level(i + 1, k + 10))
  i + (140.0 - a) / Math.max(b - a, 1)
})
let line = edge.sum() / 100.0
let stray = edge.map(|e| Math.abs(e - line)).max()
println("a shadow's edge does not step with its maps' texels: {line > 75.0 && line < 95.0 && stray < 1.5}")
println("no floor, lo not under hi, deep past 1: {refused(|| ground.baked_sun(0.0, 0.0, 1.0))} {refused(|| ground.baked_sun(0.4, 1.0, 1.0))} {refused(|| ground.baked_sun(0.4, 0.0, 1.0, deep: 1.5))}")
EOF

# mat.shade and mat.smooth on a quad facing the eye whose normals lean 60
# degrees to the left and the right at its sides: flat, one light over it all;
# smoothed, the light of each side's normal; and the sky smoothed at its sides.
cat > scene_shade.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene shade")
view.background(0, 0, 0)
view.post_process(false)
view.supersample(1)
view.sky(255, 255, 255, 255, 255, 255, backdrop: false)
let mat = view.add_material().rgb(200, 200, 200).unlit().fog(false)
let quad = view.add_mesh().material(mat)
for (x, y) in [(-4.0, -3.0), (4.0, -3.0), (4.0, 3.0), (-4.0, 3.0)] {
  quad.vertex(x, y, 0.0, x < 0.0 ? -0.866 : 0.866, 0.0, 0.5)
}
quad.tri(0, 1, 2)
quad.tri(0, 2, 3)
quad.build()
view.camera(0.0, 0.0, 5.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 60.0)
Canvas.init(160, 120)
fn shot(name) {
  view.render_3d()
  view.screenshot("shade_{name}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("shade_{name}.png")).draw(0, 0)
}
fn at(x) {
  let c = Canvas.get_pixel(x, 60)
  (c & 255, (c >> 8) & 255, (c >> 16) & 255)
}
let near = |(r, g, b), (x, y, z)| Math.abs(r - x) <= 3 && Math.abs(g - y) <= 3 && Math.abs(b - z) <= 3
# a light from the eye: head on all of it, at cosine 0.5 a half
mat.shade(0.0, 0.0, -2.0, 0.0, 1.0, 0.2, 0.4, 0.6, 1.0, 0.8, 0.6)
shot('flat')
println("a flat face takes one light: {near(at(80), (200, 160, 120)) && near(at(4), (200, 160, 120))}")
mat.smooth()
shot('round')
println("smoothed, its normals': {near(at(80), (200, 160, 120)) && at(4)[0] < 140 && at(155)[0] < 140}")
# from the right, past hi and under lo
mat.shade(-1.0, 0.0, 0.0, -0.1, 0.1, 0.0, 0.5, 0.0, 1.0, 0.0, 0.0)
shot('side')
println("past lo and hi the two lights alone: {near(at(10), (0, 100, 0)) && near(at(150), (200, 0, 0))}")
# its back, the normals turned to the eye's side: hollow, so lit on the left
quad.yaw(Math.pi)
mat.double_sided()
shot('back')
println("turned with its node, seen from behind: {near(at(10), (200, 0, 0)) && near(at(150), (0, 100, 0))}")
quad.yaw(0.0)
# the sky's white over black, all of it at grazing
mat.rgb(0, 0, 0).reflect_sky(f0: 0.0)
shot('sky')
let round = at(2)[0]
mat.smooth(false)
shot('skyflat')
println("smoothed, the sky follows the normals: {round > at(2)[0] + 40}")
let refused = |f| try {
  f()
  'no'
} catch e {
  e.kind
}
fn shade(dy, hi, k) {
  mat.shade(0.0, dy, 0.0, 0.0, hi, k, k, k, 1.0, 1.0, 1.0)
}
println("no way, lo not under hi, a light under 0: {refused(|| shade(0.0, 1.0, 0.5))} {refused(|| shade(1.0, 0.0, 0.5))} {refused(|| shade(1.0, 1.0, -0.5))}")
EOF

# point_majority: one black texel in a white 8x8 texture, seen from straight
# above and magnified some 15 pixels a texel. point draws it a square;
# point_majority keeps the pixels where it holds more than half the bilinear
# weight, (1 - |dx|)(1 - |dy|) > 1/2, about 0.61 of the square and round.
cat > scene_pmaj.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene pmaj")
# white, as the texture round the texel: only the texel counts dark
view.background(255, 255, 255)
view.post_process(false)
let img = Scene.Image.new(8, 8).fill(255, 255, 255)
img.pixel(3, 3, 0, 0, 0)
let tex = view.texture(img, false, false).wrap("clamp")
let mat = view.add_material().texture(tex).unlit()
view.add_plane(8.0, 8.0).material(mat)
view.camera(0.0, 6.93, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 60.0)
Canvas.init(160, 120)
# dark pixels of the frame drawn with `mode`
fn dark(mode) {
  tex.filter(mode)
  view.render_3d()
  view.screenshot("pmaj_{mode}.png")
  view.present()
  Canvas.clear(Canvas.rgba(255, 255, 255))
  Canvas.Sprite.from_png(FS.read("pmaj_{mode}.png")).draw(0, 0)
  mut n = 0
  for y in 0..120 {
    for x in 0..160 {
      n += 1 if (Canvas.get_pixel(x, y) & 255) < 128
    }
  }
  n
}
let square = dark("point")
let round = dark("point_majority")
let share = to_float(round) / to_float(square)
println("dark pixels: point {square}, point_majority {round}")
println("majority rounds the texel: {square > 100 && share > 0.5 && share < 0.72}")
EOF

# The stripes of scene_pmip below as a detail texture, over a grey 128 one at
# full strength, so a pixel is the stripe's black or white as it is read:
# the detail is sampled as its own filter says, so point_majority keeps the
# magnified texels pure where trilinear blends their edges, and both average
# far off.
cat > scene_dmaj.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene dmaj")
view.background(20, 24, 30)
view.post_process(false)
# the frame's pixels as the filter drew them, no downsample between
view.supersample(1)
let img = Scene.Image.new(64, 64)
for y in 0..64 {
  for x in 0..64 {
    if x % 2 == 0 { img.pixel(x, y, 0, 0, 0) } else { img.pixel(x, y, 255, 255, 255) }
  }
}
let tex = view.texture(img, false, true)
let grey = view.texture(Scene.Image.new(4, 4).fill(128, 128, 128), false, true)
# a 1 m texel, as in scene_pmip
let mat = view.add_material().texture(grey).detail(tex, 62.5, 62.5).unlit()
view.add_plane(4000.0, 4000.0).material(mat)
view.camera(0.0, 3.0, 0.0, 0.0, 0.0, 20.0, 0.0, 1.0, 0.0, 60.0)
Canvas.init(160, 120)
# pure (black or white) pixels in a near row and a far one, the detail
# drawn with `mode`
fn pure_in_rows(mode) {
  tex.filter(mode)
  view.render_3d()
  view.screenshot("dmaj_{mode}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("dmaj_{mode}.png")).draw(0, 0)
  fn pure(y) {
    mut n = 0
    for x in 0..160 {
      let r = Canvas.get_pixel(x, y) & 255
      if r <= 40 || r >= 215 { n += 1 }
    }
    n
  }
  (pure(119), pure(55))
}
let (tri_near, tri_far) = pure_in_rows("trilinear")
let (pj_near, pj_far) = pure_in_rows("point_majority")
println("near: trilinear {tri_near}, point_majority {pj_near}; far: {tri_far}, {pj_far}")
println("a detail texture's majority keeps near texels pure and averages far: {pj_near == 160 && pj_far == 0 && tri_near < 160}")
EOF

# reflect_sky on a plane seen from 3 m up: black where it is seen steeply
# down, the sky's white (view.sky, drawn behind nothing) toward the horizon;
# masked, only on the half of the texture whose alpha is 255. And a masked
# detail texture's `outside`: the alpha 0 half takes that strength.
cat > scene_rsky.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene rsky")
view.background(20, 24, 30)
view.post_process(false)
view.supersample(1)
view.sky(255, 255, 255, 255, 255, 255, backdrop: false)
let img = Scene.Image.new(2, 2)
for y in 0..2 {
  img.pixel(0, y, 0, 0, 0, 255)
  img.pixel(1, y, 0, 0, 0, 0)
}
let tex = view.texture(img, false, false).filter("point_majority")
let mat = view.add_material().texture(tex).unlit().fog(false)
view.add_plane(4000.0, 4000.0).material(mat)
view.camera(0.0, 3.0, 0.0, 0.0, 0.0, 20.0, 0.0, 1.0, 0.0, 60.0)
Canvas.init(160, 120)
fn shot(name) {
  view.render_3d()
  view.screenshot("rsky_{name}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("rsky_{name}.png")).draw(0, 0)
}
let red = |x, y| Canvas.get_pixel(x, y) & 255
# the two halves' red at row y: (the lower, the higher)
let halves = |y| (Math.min(red(10, y), red(150, y)), Math.max(red(10, y), red(150, y)))
mat.reflect_sky(strength: 1.0)
shot('all')
# the first row down that takes the sky: the plane seen glancingly, a few
# rows under the horizon (the background above it is 20)
let glancing = range(120).find(|y| red(80, y) > 200) ?? 0
let (near, far) = (red(80, 119), red(80, glancing))
println("steeply down keeps the colour, grazing takes the sky: {near < 40 && glancing > 0}")
mat.reflect_sky(strength: 1.0, masked: true)
shot('masked')
let (dry, wet) = halves(glancing + 2)
println("masked, the alpha 0 half reflects none: {dry < 30 && wet > 200}")
# and masks nothing: cut out by coverage, the alpha 0 half is dropped again,
# the background's 20 through it
mat.reflect_sky(strength: 0.0, masked: true).cutout(0.5)
shot('off')
println("strength 0 reflects none: {red(80, glancing) < 30}")
let (solid, through) = halves(100)
mat.cutout(0.0)
println("strength 0 masks nothing: {solid < 8 && through > 14 && through < 30}")
let refused = |f| try {
  f()
  'no'
} catch e {
  e.kind
}
println("f0 past 1: {refused(|| mat.reflect_sky(f0: 1.5))}")
let white = view.texture(Scene.Image.new(4, 4).fill(255, 255, 255), false, false)
println("outside under 0: {refused(|| mat.detail(white, 1.0, 1.0, masked: true, outside: -1.0))}")
mat.reflect_sky(strength: 0.0)
mat.detail(white, 1.0, 1.0, strength: 1.0, masked: true, outside: 0.5)
shot('outside')
let (land, water) = halves(100)
println("the alpha 0 half takes the outside strength: {water > 115 && water < 140 && land > 55 && land < 75}")
# the sun in it, of the light's red 200 and green 100, on the black plane: low
# ahead, its path runs to the eye; behind the eye or under the plane, none
mat.detail(nil, 1.0, 1.0).reflect_sky(strength: 0.0, sun: 50.0)
let green = |x, y| (Canvas.get_pixel(x, y) >> 8) & 255
fn lit(name, dy, dz) {
  view.sun(0.0, dy, dz, 1.0, 200, 100, 0)
  shot(name)
  range(glancing + 2, 120).map(|y| red(80, y)).reduce(0, Math.max)
}
let ahead = lit('sun', -0.3, -1.0)
let row = range(glancing + 2, 120).find(|y| red(80, y) == ahead) ?? 0
println("the sun ahead glints in its colour, no brighter: {ahead > 190 && ahead <= 201 && Math.abs(green(80, row) - 100) < 6}")
let (behind, under) = (lit('behind', -0.3, 1.0), lit('under', 0.3, -1.0))
println("behind the eye or under the plane it does not: {behind < 8 && under < 8}")
mat.reflect_sky(strength: 0.0, masked: true, sun: 50.0)
lit('sunmask', -0.3, -1.0)
# (the halves meet at the middle, where the path is)
let beside = range(120).map(|y| (red(76, y), red(84, y))).filter(|(a, b)| Math.max(a, b) > 150).collect()
println("masked, the alpha 0 half has no sun: {!beside.empty() && beside.all(|(a, b)| Math.min(a, b) < 30)}")
println("a sun or a ripple under 0, or no waves: {refused(|| mat.reflect_sky(sun: -1.0))} {refused(|| mat.reflect_sky(sun: 1.0, ripple: -1.0))} {refused(|| mat.reflect_sky(sun: 1.0, waves: 0.0))}")
# a dark detail of no strength of its own dims the path only by the ripple
let dark = view.texture(Scene.Image.new(4, 4).fill(64, 64, 64), false, false)
mat.texture(nil).rgb(0, 0, 0).detail(dark, 1.0, 1.0, strength: 0.001)
fn path(name, ripple) {
  mat.reflect_sky(strength: 0.0, sun: 0.2, ripple:)
  lit(name, -0.3, -1.0)
}
let (smooth, broken) = (path('smooth', 0.0), path('broken', 12.0))
println("the ripple breaks the path where the detail is dark: {smooth > 40 && broken < smooth / 2}")
EOF

cat > scene_edge.cul <<'EOF'
# edge_fade and rim: a sphere (the primitive's normals) and a card whose alpha
# is the facing, read pixel by pixel at 1x
let view = Scene.View.new(160, 120, "scene edge")
view.background(20, 20, 20)
view.post_process(false)
view.supersample(1)
let mat = view.add_material().rgb(255, 255, 255).unlit().fog(false)
let ball = view.add_sphere(1.0).material(mat)
view.camera(0.0, 0.0, 6.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 30.0)
Canvas.init(160, 120)
fn shot(name) {
  view.render_3d()
  view.screenshot("edge_{name}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("edge_{name}.png")).draw(0, 0)
}
let red = |x, y| Canvas.get_pixel(x, y) & 255
# the ball's radius on the screen, from the frame with nothing faded
shot('whole')
let rad = range(160).filter(|x| red(x, 60) > 128).collect().size() / 2.0
# the share of the pixels between lo and hi radii from the middle that are
# brighter than `at`
fn share(lo, hi, at) {
  mut (n, lit) = (0, 0)
  for y in 0..120 {
    for x in 0..160 {
      let d = Math.sqrt((x - 79.5) ** 2 + (y - 59.5) ** 2) / rad
      continue unless d >= lo && d < hi
      n += 1
      lit += 1 if red(x, y) > at
    }
  }
  n == 0 ? 0.0 : lit / to_float(n)
}
println("the ball is drawn whole: {rad > 20.0 && share(0.0, 0.9, 128) > 0.99}")
mat.edge_fade(0.0, 0.6)
shot('faded')
let (middle, outline) = (share(0.0, 0.5, 128), share(0.85, 0.97, 128))
println("faced squarely it is whole, toward its outline it thins: {middle > 0.99 && outline > 0.1 && outline < 0.85}")
# inset: a ball whose alpha is where its edge stands, 0.6 of the facing (153),
# is drawn as one 0.8 of its radius, whole to near there and nothing past it;
# at 0, as without
let inset = |a| mat.texture(view.texture(Scene.Image.new(1, 1).fill(255, 255, 255, a), false, false)).edge_fade(0.0, 0.2, inset: true)
inset(153)
shot('inset')
println("inset, its edge stands where the alpha says: {share(0.0, 0.75, 128) > 0.99 && share(0.82, 0.97, 128) == 0.0}")
inset(0)
shot('inset0')
println("inset by 0, at its outline: {share(0.0, 0.95, 128) > 0.99}")
mat.texture(nil)
mat.edge_fade(0.0, 0.0)
shot('off')
println("equal is off: {share(0.85, 0.97, 128) > 0.99}")
# the rim: grey, the light behind the ball coming toward the eye; then from
# behind the eye
mat.rgb(100, 100, 100).rim(0.0, 0.0, 1.0, 120, 120, 120, 1.0)
shot('backlit')
let (lit_middle, lit_outline) = (share(0.0, 0.5, 150), share(0.85, 0.97, 150))
mat.rim(0.0, 0.0, 1.0, 120, 120, 120, 0.0)
shot('rimoff')
println("k 0 is off: {share(0.0, 0.97, 150) == 0.0}")
mat.rim(0.0, 0.0, -1.0, 120, 120, 120, 1.0)
shot('frontlit')
let front = share(0.0, 0.97, 150)
println("backlit, the outline takes the rim, the middle not: {lit_outline > 0.1 && lit_middle < 0.02 && front == 0.0}")
# a card facing the eye whose alpha is the facing: 255, 128, 1 and 0 in four
# columns
ball.hide()
let img = Scene.Image.new(4, 1)
for x, a in [255, 128, 1, 0].enumerate() {
  img.pixel(x, 0, 255, 255, 255, a)
}
let full = view.texture(Scene.Image.new(4, 1).fill(255, 255, 255), false, false).filter("point")
let card_mat = view.add_material().texture(full).unlit().fog(false).cutout(0.5)
let card = view.add_plane(2.0, 0.5).material(card_mat).pitch(Math.pi / 2.0)
# the card's span on the screen, whole; then its texels' alpha the facing
shot('span')
let cols = range(160).filter(|x| red(x, 60) > 128).collect()
let (x0, x1) = (cols.min() ?? 0, cols.max() ?? 0)
let quarter = (x1 - x0 + 1) / 4.0
card_mat.texture(view.texture(img, false, false).filter("point")).edge_fade(0.0, 1.0, alpha: true)
shot('card')
# the share of the lit pixels in column i of the four, rows about the middle
fn column(i) {
  mut (n, lit) = (0, 0)
  for x in to_long(x0 + i * quarter + 2.0)..to_long(x0 + (i + 1) * quarter - 2.0) {
    for y in 57..63 {
      n += 1
      lit += 1 if red(x, y) > 128
    }
  }
  n == 0 ? -1.0 : lit / to_float(n)
}
let shares = range(4).map(|i| column(i)).collect()
let (c0, c1, c2, c3) = (shares[0], shares[1], shares[2], shares[3])
println("the alpha is the facing, not coverage: {c0 > 0.99 && c1 > 0.3 && c1 < 0.7 && c2 >= 0.0 && c2 < 0.1 && c3 == 0.0}")
# with no fade the alpha still is the facing: any above 0 covers its texel
card_mat.edge_fade(0.0, 0.0, alpha: true)
shot('cover')
let covered = range(4).map(|i| column(i)).collect()
println("any alpha above 0 covers: {covered[0] > 0.99 && covered[1] > 0.99 && covered[2] > 0.99 && covered[3] == 0.0}")
# inset, the alpha is read between the texels' middles, point filtered or not:
# from 0 in the second column to 255 in the third the edge is part way in (the
# card leant back to face the eye by 0.9)
let step = Scene.Image.new(4, 1)
for x, a in [0, 0, 255, 255].enumerate() {
  step.pixel(x, 0, 255, 255, 255, a)
}
card_mat.texture(view.texture(step, false, false).filter("point")).edge_fade(0.5, 0.55, inset: true)
card.pitch(Math.pi / 2.0 - 0.451)
shot('between')
let between = range(4).map(|i| column(i)).collect()
println("inset, its edge runs between the texels: {between[1] > 0.99 && between[2] > 0.1 && between[2] < 0.6 && between[3] == 0.0}")
card.pitch(Math.pi / 2.0)
card_mat.edge_fade(0.0, 0.0, alpha: true)
let refused = |f| try {
  f()
  'no'
} catch e {
  e.kind
}
println("gone past whole: {refused(|| mat.edge_fade(0.6, 0.2))}")
println("whole past 1: {refused(|| mat.edge_fade(0.0, 1.5))}")
println("alpha and inset: {refused(|| mat.edge_fade(0.0, 0.5, alpha: true, inset: true))}")
let white = view.texture(Scene.Image.new(4, 4).fill(255, 255, 255), false, false)
let masked = |m| m.detail(white, 1.0, 1.0, masked: true)
let mirror = |m| m.reflect_sky(strength: 1.0, masked: true)
let fresh = || view.add_material().texture(white)
let by_alpha = |m| m.edge_fade(0.0, 1.0, alpha: true)
println("with a masked detail: {refused(|| masked(card_mat))} {refused(|| by_alpha(masked(fresh())))}")
println("with a masked reflect_sky: {refused(|| mirror(by_alpha(fresh())))} {refused(|| by_alpha(mirror(fresh())))}")
println("a rim with no way, or k under 0: {refused(|| mat.rim(0.0, 0.0, 0.0, 1, 1, 1, 1.0))} {refused(|| mat.rim(0.0, 0.0, 1.0, 1, 1, 1, -1.0))}")
# Two balls in one frame by the same program (both cut out), the faded one
# drawn first: the plain one keeps none of its edge fade or rim, its pixels
# as they are with the other hidden
card.hide()
let first = view.add_material().rgb(100, 100, 100).unlit().fog(false).cutout(0.5)
  .edge_fade(0.0, 0.6).rim(0.0, 0.0, 1.0, 120, 120, 120, 1.0)
let second = view.add_material().rgb(100, 100, 100).unlit().fog(false).cutout(0.5)
view.add_sphere(0.6).material(first).move(-1.0, 0.0, 0.0).order(1)
view.add_sphere(0.6).material(second).move(1.0, 0.0, 0.0).order(2)
shot('both')
# the right ball's rows: a hole between its first and last pixel, or a pixel
# the rim lit, is the left one's left over
mut (holes, rimmed, rows) = (0, 0, 0)
for y in 0..120 {
  let xs = range(80, 160).filter(|x| red(x, y) > 50).collect()
  continue if xs.empty()
  rows += 1
  holes += range(xs[0], xs[-1] + 1).filter(|x| red(x, y) <= 50).collect().size()
  rimmed += xs.filter(|x| red(x, y) > 150).size()
}
let lit_left = range(80).flat_map(|x| range(120).map(|y| red(x, y))).filter(|r| r > 150).collect().size()
println("a surface keeps none of the one drawn before's: {rows > 20 && holes == 0 && rimmed == 0 && lit_left > 0}")
EOF

cat > scene_pmip.cul <<'EOF'
# The frame is read pixel by pixel as the filters drew it: 320 x 240 at 1x,
# so no downsample of the window's supersample greys a pixel a texel edge
# crosses (the 2x window's 160 x 120, its own sample of each pixel)
let W = 320
let view = Scene.View.new(W, 240, "scene pmip")
view.background(20, 24, 30)
view.sun(0.0, -1.0, -0.3, 1.0, 255, 255, 255)
view.ambient(0.6, 255, 255, 255)
let img = Scene.Image.new(64, 64)
for y in 0..64 {
  for x in 0..64 {
    if x % 2 == 0 { img.pixel(x, y, 0, 0, 0) } else { img.pixel(x, y, 255, 255, 255) }
  }
}
let tex = view.texture(img, false, true)
# the plane's UV spans it once; 4000 m / 64 texels = a 1 m texel
let mat = view.add_material().texture(tex).unlit().uv(62.5, 62.5, 0.0, 0.0)
view.add_plane(4000.0, 4000.0).material(mat)
view.camera(0.0, 3.0, 0.0, 0.0, 0.0, 20.0, 0.0, 1.0, 0.0, 60.0)
view.post_process(false)
view.supersample(1)
Canvas.init(W, 240)
# pure (black or white) pixels in one row of the frame drawn with `mode`
# (nil: the filter as it was left)
fn pure_in_rows(mode) {
  tex.filter(mode) if mode != nil
  view.render_3d()
  view.screenshot("pmip_{mode}.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("pmip_{mode}.png")).draw(0, 0)
  fn pure(y) {
    mut n = 0
    for x in 0..W {
      let r = Canvas.get_pixel(x, y) & 255
      if r <= 40 || r >= 215 { n += 1 }
    }
    n
  }
  (pure(239), pure(111))
}
let (pm_near, pm_far) = pure_in_rows("point_mipmap")
let (tri_near, tri_far) = pure_in_rows("trilinear")
let (pt_near, pt_far) = pure_in_rows("point")
let (pj_near, pj_far) = pure_in_rows("point_majority")
println("majority keeps near texels pure and averages far: {pj_near == W && pj_far == 0}")
let (pc_near, pc_far) = pure_in_rows("point_coverage")
println("point_coverage near {pc_near} far {pc_far}")
println("near stays sharp: {pm_near == W && pt_near == W && tri_near < W}")
println("far is averaged: {pm_far == 0 && tri_far == 0 && pt_far > 0}")
println("coverage greys only the edges: {pc_near >= W * 3 / 4 && pc_near < W && pc_far == 0}")
tex.filter("no_such_mode")
view.render_3d()
view.present()
println("unknown name keeps the last filter: {pure_in_rows(nil)[0] == pc_near}")
# anisotropy: the stripes run away from the camera, so a row ~25 m off is
# shrunk across them some 4x less than along them. Read once, the level its
# long axis picks greys them all; read 16 times along it, the level its short
# axis picks keeps them. Set back to 1, the frame is as it was.
fn pure_at(n, y) {
  tex.anisotropy(n)
  view.render_3d()
  view.screenshot("pmip_aniso.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("pmip_aniso.png")).draw(0, 0)
  mut k = 0
  for x in 0..W {
    let r = Canvas.get_pixel(x, y) & 255
    if r <= 40 || r >= 215 { k += 1 }
  }
  k
}
let once = pure_at(1, 105)
let along = pure_at(16, 105)
println("anisotropy pure pixels in row 105: {once} once, {along} along")
println("anisotropy keeps slanted stripes: {once == 0 && along >= W / 4}")
println("anisotropy 1 reads as before: {pure_at(1, 239) == pc_near}")
# point_majority reads the majority only where a texel spans two pixels or
# more along the long axis too: a slanted footprint shrunk along it is read
# along it, as point_coverage reads it
tex.filter("point_majority")
println("majority reads a slanted footprint along it: {pure_at(16, 105) == along}")
tex.filter("point_coverage")
fn refused(n) {
  try {
    tex.anisotropy(n)
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
println(refused(0))
println(refused(17))
EOF

# texture_mips: a red full-size level and green levels below it. The plane is
# seen to the horizon, so the bottom row samples level 0 and the far row a deep
# level. Averaging a red level 0 would stay red all the way out; green there
# means the levels passed in are the ones the GPU read. Then the refusals.
cat > scene_tmips.cul <<'EOF2'
let view = Scene.View.new(160, 120, "scene tmips")
view.background(20, 24, 30)
view.sun(0.0, -1.0, -0.3, 1.0, 255, 255, 255)
view.ambient(0.6, 255, 255, 255)
fn level(n, r, g) { Scene.Image.new(n, n).fill(r, g, 0, 255) }
fn chain() {
  [level(64, 255, 0), level(32, 0, 255), level(16, 0, 255), level(8, 0, 255),
   level(4, 0, 255), level(2, 0, 255), level(1, 0, 255)]
}
let tex = view.texture_mips(chain())
let mat = view.add_material().texture(tex).unlit().uv(62.5, 62.5, 0.0, 0.0)
view.add_plane(4000.0, 4000.0).material(mat)
view.camera(0.0, 3.0, 0.0, 0.0, 0.0, 20.0, 0.0, 1.0, 0.0, 60.0)
view.post_process(false)
Canvas.init(160, 120)
view.render_3d()
view.screenshot("tmips.png")
view.present()
Canvas.clear(Canvas.rgba(0, 0, 0))
Canvas.Sprite.from_png(FS.read("tmips.png")).draw(0, 0)
let near = Canvas.get_pixel(80, 119)
let far = Canvas.get_pixel(80, 48)
println("size {tex.width()}x{tex.height()}")
println("near is level 0: {(near & 255) > 200 && ((near >> 8) & 255) < 50}")
println("far is a given level: {(far & 255) < 50 && ((far >> 8) & 255) > 200}")
# mip_bias: the bottom row reads level 0 some 4 levels finer than 1x1 of a
# pixel; 6 levels coarser it reads the green ones, as point_coverage, which
# picks its levels itself, does too, and 0 takes it back to level 0
fn near_green(mode, bias) {
  tex.filter(mode).mip_bias(bias)
  view.render_3d()
  view.screenshot("tmips_bias.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("tmips_bias.png")).draw(0, 0)
  let c = Canvas.get_pixel(80, 119)
  (c & 255) < 50 && ((c >> 8) & 255) > 200
}
println("mip_bias reads coarser levels: {near_green('trilinear', 6.0)} {near_green('point_coverage', 6.0)} {near_green('point_coverage', 0.0)}")
fn err(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
println(err(fn () { view.texture_mips([]) }))
println(err(fn () { view.texture_mips(chain()[..3]) }))
println(err(fn () { view.texture_mips([level(64, 0, 0), level(16, 0, 0)]) }))
println(err(fn () { view.texture_mips([level(64, 0, 0), level(32, 0, 0), level(8, 0, 0), level(8, 0, 0),
                               level(4, 0, 0), level(2, 0, 0), level(1, 0, 0)]) }))
println(err(fn () { view.texture_mips(5) }))
println(err(fn () { view.texture_mips([level(1, 0, 0), 5]) }))
let rect = view.texture_mips([Scene.Image.new(4, 2), Scene.Image.new(2, 1), Scene.Image.new(1, 1)], false)
println("rect {rect.width()}x{rect.height()}")
EOF2

# node.load: one quad pushed vertex by vertex and the same quad handed over as
# packed bytes draw the same frame, its positions f32 or four i16 a vertex in
# units the node's scale turns back; a bad length or index is refused; and a
# million vertices go up in well under a second (16 nodes of 65535).
cat > scene_mload.cul <<'EOF2'
let view = Scene.View.new(160, 120, "scene mload")
view.background(20, 24, 30)
view.sun(0.0, -1.0, -0.3, 1.0, 255, 255, 255)
view.ambient(0.6, 255, 255, 255)
view.camera(0.0, 0.0, 0.0, 0.0, 0.0, 5.0, 0.0, 1.0, 0.0, 60.0)
view.post_process(false)
Canvas.init(160, 120)
let checks = view.checker(8, 2, 255, 255, 255, 40, 40, 40)
let mat = view.add_material().texture(checks).unlit()
let pos = [-1.0, -1.0, 5.0,  1.0, -1.0, 5.0,  1.0, 1.0, 5.0,  -1.0, 1.0, 5.0]
let nrm = [0.0, 0.0, -1.0,  0.0, 0.0, -1.0,  0.0, 0.0, -1.0,  0.0, 0.0, -1.0]
let uvs = [0.0, 1.0,  1.0, 1.0,  1.0, 0.0,  0.0, 0.0]
let cols = [255, 255, 255, 255,  255, 128, 128, 255,  128, 255, 128, 255,  128, 128, 255, 255]
let idx = [0, 2, 1,  0, 3, 2]
fn shot(path) {
  view.render_3d()
  view.screenshot(path)
  view.present()
  FS.read(path)
}
let empty = shot("mload_e.png")
let pushed = view.add_mesh().material(mat)
for i in 0..4 {
  pushed.color(cols[4 * i], cols[4 * i + 1], cols[4 * i + 2])
  pushed.vertex_uv(pos[3 * i], pos[3 * i + 1], pos[3 * i + 2], 0.0, 0.0, -1.0, uvs[2 * i], uvs[2 * i + 1])
}
pushed.tri(0, 2, 1).tri(0, 3, 2).build()
let a = shot("mload_a.png")
pushed.hide()
let loaded = view.add_mesh().material(mat)
let packed_cols = String.pack("u8", cols)
loaded.load(String.pack("f32", pos), String.pack("u16", idx), String.pack("f32", nrm),
            String.pack("f32", uvs), packed_cols)
let b = shot("mload_b.png")
println("vertices {loaded.vertex_count()}")
println("bound {loaded.bound_radius():.4f}, pushed {pushed.bound_radius():.4f}")
println("same frame: {a == b}")
# The positions as four i16 a vertex (x, y, z and a spare, which is not
# read), sixty-fourths of a unit the node's scale turns back (a power of two,
# so the same floats): the same frame, the bound in those sixty-fourths.
mut q = []
for i in 0..4 {
  for k in 0..3 { q.push(to_long(pos[3 * i + k] * 64)) }
  q.push(1000 * (i + 1))
}
let shorts = String.pack("i16", q)
loaded.hide()
let quant = view.add_mesh().material(mat).scale(1.0 / 64)
quant.load(shorts, String.pack("u16", idx), String.pack("f32", nrm), String.pack("f32", uvs), packed_cols, "i16")
println("i16 positions: same frame {shot("mload_q.png") == a}, vertices {quant.vertex_count()}, bound {quant.bound_radius():.1f}")
quant.hide()
loaded.show()
let bare = view.add_mesh().material(view.add_material().rgb(255, 0, 0).unlit())
bare.load(String.pack("f32", pos), String.pack("u16", idx))
loaded.hide()
let c = shot("mload_c.png")
println("drawn: {a != empty && c != empty && c != a}")
# Normals and uvs left out read as up-facing and zero (the context's shared
# buffers): the same frame as a mesh handed those values, lit (the sun reads
# the normal) and textured (the texel at uv 0, 0). Zero uvs are also what GL
# reads for an attribute with no array, so the normals tell the shared
# buffer apart; `half` leaves out the normals alone.
let lit = view.add_material().texture(checks)
let up = String.pack("f32", [0.0, 1.0, 0.0,  0.0, 1.0, 0.0,  0.0, 1.0, 0.0,  0.0, 1.0, 0.0])
let zero = String.pack("f32", [0.0, 0.0,  0.0, 0.0,  0.0, 0.0,  0.0, 0.0])
bare.hide()
let given = view.add_mesh().material(lit)
given.load(String.pack("f32", pos), String.pack("u16", idx), up, zero)
let g = shot("mload_g.png")
given.hide()
let left = view.add_mesh().material(lit)
left.load(String.pack("f32", pos), String.pack("u16", idx))
let l = shot("mload_l.png")
left.hide()
let half = view.add_mesh().material(lit)
half.load(String.pack("f32", pos), String.pack("u16", idx), "", zero)
let h = shot("mload_h.png")
println("left out reads up and zero: {g != empty && l == g && h == g}")
half.hide()
let left_q = view.add_mesh().material(lit).scale(1.0 / 64)
left_q.load(shorts, String.pack("u16", idx), positions_as: "i16")
println("i16 with them left out: {shot("mload_lq.png") == g}")
left_q.hide()
bare.show()
fn err(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
# load_colours: the colours alone again draws what a whole load with them
# draws, on a mesh that had colours, one that had none, and i16 positions.
bare.hide()
let white = String.pack("u8", [255, 255, 255, 255,  255, 255, 255, 255,  255, 255, 255, 255,  255, 255, 255, 255])
loaded.show()
loaded.load_colours(white)
let w = shot("mload_cw.png")
loaded.load_colours(packed_cols)
println("recoloured: {w != a && shot("mload_cr.png") == a}, vertices {loaded.vertex_count()}")
loaded.hide()
let plain = view.add_mesh().material(mat)
plain.load(String.pack("f32", pos), String.pack("u16", idx), String.pack("f32", nrm), String.pack("f32", uvs))
let before = shot("mload_pw.png")
plain.load_colours(packed_cols)
println("colours onto a mesh without: {before == w && shot("mload_pc.png") == a}")
plain.hide()
quant.show()
quant.load_colours(white)
let qw = shot("mload_qw.png")
quant.load_colours(packed_cols)
println("recoloured i16: {qw == w && shot("mload_qc.png") == a}")
quant.hide()
bare.show()
println(err(fn () { loaded.load_colours(String.pack("u8", [1, 2, 3])) }))
println("nothing uploaded: {err(fn () { view.add_mesh().load_colours(white) })}")
println("a box: {err(fn () { view.add_box(1.0, 1.0, 1.0).hide().load_colours(white) })}")
# built: it has an uploaded mesh of its own (a quad a segment)
let lines = view.add_lines()
lines.facing(0.0, 0.0, 1.0).segment(0.0, 0.0, 0.0, 1.0, 0.0, 0.0).build()
lines.hide()
println("built lines: {err(fn () { lines.load_colours(String.pack("u8", iota(24).map(|_| 255))) })}")
let P = String.pack("f32", pos)
let short_p = String.pack("u8", [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11])
let short_i = String.pack("u8", [1, 2, 3, 4, 5])
let I = String.pack("u16", idx)
let n = view.add_mesh()
println(err(fn () { n.load(short_p, I) }))
println(err(fn () { n.load(P, short_i) }))
println(err(fn () { n.load(P, I, short_p) }))
println(err(fn () { n.load(P, I, "", P) }))
println(err(fn () { n.load(P, I, "", "", P) }))
println(err(fn () { n.load(short_p, I, positions_as: "i16") }))
println(err(fn () { n.load(P, I, positions_as: "u16") }))
# refused, i16 positions stay as the f32 of the same units
let kept = view.add_mesh()
kept.load(shorts, String.pack("u16", [0, 1, 9]), positions_as: "i16")
println("a refused i16 load keeps its vertices: {kept.vertex_count()}, drawing nothing: {shot("mload_k.png") == c}")
# ... as the f32 of the same units: built once the index names a vertex, its
# bound is the i16 mesh's
for _ in 0..6 { kept.vertex(0.0, 0.0, 0.0, 0.0, 0.0, -1.0) }
kept.build()
println("built from them: {kept.vertex_count()} vertices, bound {kept.bound_radius():.1f}")
kept.hide()
n.load(P, String.pack("u16", [0, 1, 9]))
println("index past the vertices draws nothing: {shot("mload_d.png") == c}")
# the refused load keeps its vertices, its normals and uvs left out: vertices
# pushed after it until the index names one build with every array whole
for _ in 0..6 { n.vertex(0.0, 0.0, 5.0, 0.0, 0.0, -1.0) }
n.build()
println("pushed after a refused load: {n.vertex_count()}")
# a million vertices
mut flat = []
for i in 0..65535 { flat.push((i % 256) * 1.0); flat.push(0.0); flat.push(0.0) }
let big_p = String.pack("f32", flat)
mut seq = []
for i in 0..65535 { seq.push(i) }
let big_i = String.pack("u16", seq)
let t0 = Time.now()
for k in 0..16 { view.add_mesh().load(big_p, big_i) }
let fast = Time.now() - t0 < Time.seconds(1)
println("a million vertices load fast: {fast}")
# a mesh of a dropped view: its buffer names may be another's in the next
view.drop()
let again = Scene.View.new(160, 120, "scene mload again")
println("a dropped view's mesh: {err(fn () { loaded.load_colours(white) })}")
EOF2

# height_fog: a magenta slab seen through white fog. The green channel is the
# fog's share (magenta has none, white has all). From 3000 m looking straight
# down at the ground the haze column is thin, so the slab stays magenta; from
# the slab's own height 30 km out (a level line, where the height difference
# is 0) the same fog is dense. fog() afterwards takes the fog back, and a bad
# argument leaves it alone.
cat > scene_hfog.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene hfog")
view.background(20, 24, 30)
view.sun(0.0, -1.0, -0.3, 1.0, 255, 255, 255)
view.ambient(0.6, 255, 255, 255)
view.clip_planes(1.0, 60000.0)
view.post_process(false)
let magenta = view.add_material().rgb(255, 0, 255).unlit()
view.add_plane(4000.0, 4000.0).material(magenta)
view.add_box(4000.0, 4000.0, 10.0).move(0.0, 10.0, 30000.0).material(magenta)
Canvas.init(160, 120)
fn green_at_centre(ex, ey, ez, tx, ty, tz) {
  view.camera(ex, ey, ez, tx, ty, tz, 0.0, 1.0, 0.0, 40.0)
  view.render_3d()
  view.screenshot("hfog.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("hfog.png")).draw(0, 0)
  (Canvas.get_pixel(80, 60) >> 8) & 255
}
fn down() { green_at_centre(0.0, 3000.0, 0.0, 0.0, 0.0, 1.0) }
fn level() { green_at_centre(0.0, 10.0, 0.0, 0.0, 10.0, 30000.0) }
let clear_view = (down(), level())
view.height_fog(1.0 / 30000.0, 1.0 / 1200.0, 255, 255, 255)
let foggy = (down(), level())
println("clear without fog: {clear_view[0] < 8 && clear_view[1] < 8}")
println("down stays clear: {foggy[0] < 40} level hazes: {foggy[1] > 100 && foggy[1] < 220}")
view.height_fog(-1.0, 0.0, 0, 0, 0)
view.height_fog(0.001, Math.sqrt(-1.0), 0, 0, 0)
println("bad arguments keep the fog: {level() == foggy[1]}")
view.height_fog(1.0 / 30000.0, 0.0, 255, 255, 255)
println("falloff 0 is uniform: {level() > 100}")
view.fog(1.0e8, 2.0e8, 255, 255, 255)
println("fog() takes over: {level() < 8}")
EOF

# Blends, judged by pixels: one plate per blend, colour (100, 200, 40), over a
# ground (200, 160, 120) that takes no fog, at coverage 0, a half and 1, then
# wholly in fog. Each meets the ground by its coverage, and fog carries it to
# the colour that leaves the ground as it was: over to the fog's, add and screen
# to black, multiply to white. A multiply line stands for the line shader, and
# an over plate brighter than 1 is clipped before its coverage weighs it.
cat > scene_blend.cul <<'EOF'
let view = Scene.View.new(160, 120, "scene blend")
view.background(20, 24, 30)
view.post_process(false)
view.camera(0.0, 0.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
let under = view.add_material().rgb(200, 160, 120).unlit().fog(false)
view.add_box(30.0, 30.0, 0.2).material(under)
fn flat(blend) { view.add_material().rgb(100, 200, 40).unlit().blend(blend) }
let plates = [flat("over"), flat("add"), flat("multiply"), flat("screen")]
for i, m in plates.enumerate() {
  view.add_box(1.6, 1.6, 0.2).move(-3.0 + 2.0 * i, 0.0, 2.0).material(m)
}
view.add_lines(9.0).material(flat("multiply")).segment(-4.0, -2.5, 2.0, 4.0, -2.5, 2.0).build()
Canvas.init(160, 120)
fn shot() {
  view.render_3d()
  view.screenshot("blend.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("blend.png")).draw(0, 0)
}
fn check(label, x, y, want) {
  let v = Canvas.get_pixel(x, y)
  let got = [v & 255, (v >> 8) & 255, (v >> 16) & 255]
  let near = [0, 1, 2].all(|i| Math.abs(got[i] - want[i]) <= 2)
  println(near ? "{label}: true" : "{label}: {got}, want {want}")
}
fn row(label, opacity, over, add, multiply, screen) {
  for m in plates {
    m.opacity(opacity)
  }
  shot()
  check("{label}, over", 31, 60, over)
  check("{label}, add", 64, 60, add)
  check("{label}, multiply", 96, 60, multiply)
  check("{label}, screen", 129, 60, screen)
}
let G = [200, 160, 120]
row("coverage 0", 0, G, G, G, G)
row("coverage half", 128, [150, 180, 80], [250, 255, 140], [139, 143, 69], [211, 197, 131])
row("coverage 1", 255, [100, 200, 40], [255, 255, 160], [78, 125, 19], [222, 235, 141])
check("a multiply line", 80, 100, [78, 125, 19])
# Its smoothed edges are coverage too: down a column across it, every pixel is
# the ground met by one share in all the channels (red gives it), some of them
# part way.
mut part_way = false
mut one_share = true
for y in 90..111 {
  let v = Canvas.get_pixel(80, y)
  let got = [v & 255, (v >> 8) & 255, (v >> 16) & 255]
  let share = (G[0] - got[0]) / (G[0] * (1.0 - 100.0 / 255.0))
  for i, c in [100, 200, 40].enumerate() {
    let want = G[i] * (1.0 - share * (1.0 - c / 255.0))
    one_share = false if Math.abs(got[i] - want) > 3.0
  }
  part_way = true if share > 0.2 && share < 0.8
}
println("a multiply line's edges: part way {part_way}, one share {one_share}")
view.fog(1.0, 2.0, 40, 90, 220)
row("fogged", 255, [40, 90, 220], G, G, G)
check("a fogged multiply line", 80, 100, G)
row("fogged, coverage half", 128, [120, 125, 170], G, G, G)
view.fog(1.0e8, 2.0e8, 0, 0, 0)
plates[0].emissive(255, 255, 255, 4.0).opacity(128)
shot()
check("brighter than 1, over", 31, 60, [228, 208, 188])
EOF

# Scene.Image needs no window, so this program opens none: the one part of Scene
# that runs with no display at all, and the one whose answers are exact pixels.
cat > scene_image.cul <<'EOF'
let img = Scene.Image.new(8, 8)
img.fill(0, 0, 0)
img.rect(0, 0, 4, 4, 255, 0, 0)
img.pixel(7, 7, 0, 255, 0)
println("px {img.get(1, 1)} {img.get(6, 6)} {img.get(7, 7)} size {img.width()}x{img.height()}")
let png = img.to_png()
let back = Scene.Image.from_png(png)
println("roundtrip {png.size() > 0} {back.get(1, 1) == img.get(1, 1)} {back.get(7, 7) == img.get(7, 7)} {back.width()}")
# channel rounding at a gradient's far end is libm's business; the direction is ours
let g = Scene.Image.new(4, 4).gradient(255, 0, 0, 0, 0, 255)
println("gradient v: top-red {g.get(0, 0) >> 24 == 255} bottom-blue {(g.get(0, 3) >> 8) & 255 >= 250}")
let gh = Scene.Image.new(4, 4).gradient(255, 0, 0, 0, 0, 255, 90)
println("gradient h: left-red {gh.get(0, 0) >> 24 == 255} right-blue {(gh.get(3, 0) >> 8) & 255 >= 250}")
let n = Scene.Image.new(4, 4).fill(128, 128, 128).to_normal(1.0)
println("flat normal {n.get(2, 2)}")
# height rising down the image: the normal leans up (Y follows +V), X untouched
let slope = Scene.Image.new(4, 4).gradient(0, 0, 0, 255, 255, 255).to_normal(1.0)
println("downhill normal leans up {((slope.get(1, 1) >> 16) & 255) < 128} x flat {Math.abs((slope.get(1, 1) >> 24) - 128) <= 1}")
let c = img.copy().flip_h().flip_v()
println("copy flipped {c.get(7, 7)} {c.get(0, 0)}")
let big = Scene.Image.new(2, 2).fill(10, 20, 30).resize(6, 6).crop(1, 1, 3, 3)
println("resize+crop {big.width()}x{big.height()} {big.get(0, 0)}")
let rad = Scene.Image.new(9, 9).gradient_radial(0.0, 255, 255, 255, 0, 0, 0)
println("radial centre brighter {rad.get(4, 4) >> 24 > rad.get(0, 0) >> 24}")
let nz = Scene.Image.new(8, 8).fill(100, 100, 100).noise(7, 2.0, 128).cellular(4, 64).blur(1).tint(255, 200, 200).brightness(10).grayscale().invert().rotate(90)
println("passes ran {nz.width()}x{nz.height()}")
# grayscale is the one whole-image pass raylib implements as a reformat, and
# everything here reads RGBA8: the channels must come back equal with alpha
# intact, and to_normal() (which indexes by 4) must not walk off the buffer.
let gs = Scene.Image.new(8, 8).fill(20, 90, 200).grayscale()
let gp = gs.get(1, 1)
println("grayscale stays rgba8 {(gp >> 24) == ((gp >> 16) & 255)} {((gp >> 16) & 255) == ((gp >> 8) & 255)} alpha {gp & 255}")
println("grayscale then normal {gs.to_normal(1.0).get(1, 1)}")
let l = Scene.Image.new(8, 8).line(0.0, 0.0, 7.0, 7.0, 1, 255, 255, 255).triangle(0.0, 7.0, 7.0, 7.0, 7.0, 0.0, 0, 0, 255).circle(4, 4, 1, 0, 255, 0).circle_line(4, 4, 3, 255, 0, 0).rect_line(0, 0, 8, 8, 9, 9, 9)
println("shapes {l.get(0, 0)} {l.get(4, 4)}")
let stamp = Scene.Image.new(4, 4).fill(0, 0, 255)
let onto = Scene.Image.new(8, 8).fill(0, 0, 0).blit(stamp, 2, 2).blit_rot(stamp, 6.0, 6.0, 45.0, 0.5)
println("blit {onto.get(3, 3)} {onto.get(0, 0)}")
let t = Scene.Image.new(16, 8).text("hi", 0, 0, 8, 255, 255, 255)
println("text without a window: {t.get(1, 1)}")
let bad = try {
  Scene.Image.from_png("not a png")
  "accepted"
} catch e {
  e.kind
}
println("bad png: {bad}")
# A size raylib cannot count in int is refused before raylib sees it: past
# that, it allocated a few bytes and filled all w*h pixels into them.
fn refused(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
let past_raylib = refused(fn () {
  Scene.Image.new(24000, 24000)
})
println("image 24000x24000: {past_raylib}")
let past_int = refused(fn () {
  Scene.Image.new((1 << 32) + 4, 3)
})
println("image past int: {past_int}")
let negative = refused(fn () {
  Scene.Image.new(-1, 3)
})
println("image negative: {negative}")
let kept = Scene.Image.new(4, 4).fill(1, 2, 3)
let resized = refused(fn () {
  kept.resize(40000, 40000)
})
println("resize 40000x40000: {resized}")
println("refused resize keeps {kept.width()}x{kept.height()} {kept.get(0, 0)}")
EOF

[ -n "${GITHUB_ACTIONS:-}" ] && prefix="::error::" || prefix="ERROR: "
fail=0
for engine in "--vm" "--jit"; do
  if ! "$CULEBRA" "$engine" scene_image.cul > "img${engine}.txt" 2> "img${engine}.err"; then
    echo "${prefix}scene_api_test: Image program $engine exited non-zero:" >&2
    cat "img${engine}.txt" "img${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
if ! diff "img--vm.txt" "img--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree on Scene.Image:" >&2
  cat diff.txt >&2
  exit 1
fi
# Exact pixels: the CPU raster is the same bytes on every platform.
for want in "px 4278190335 255 16711935 size 8.0x8.0" \
            "roundtrip true true true 8.0" \
            "gradient v: top-red true bottom-blue true" \
            "gradient h: left-red true right-blue true" \
            "flat normal 2155937791" \
            "downhill normal leans up true x flat true" \
            "copy flipped 4278190335 16711935" \
            "resize+crop 3.0x3.0 169090815" \
            "radial centre brighter true" \
            "passes ran 8.0x8.0" \
            "grayscale stays rgba8 true true alpha 255" \
            "grayscale then normal 2155937791" \
            "shapes 151587327 16711935" \
            "blit 65535 255" \
            "text without a window: 0" \
            "bad png: RuntimeError" \
            "image 24000x24000: ValueError: Scene.Image.new: 24000x24000 is too large" \
            "image past int: ValueError: Scene.Image.new: 4294967300x3 is too large" \
            "image negative: ValueError: Scene.Image.new: width and height must not be negative, got -1x3" \
            "resize 40000x40000: ValueError: img.resize: 40000x40000 is too large" \
            "refused resize keeps 4.0x4.0 16909311"; do
  if ! grep -qxF "$want" "img--vm.txt"; then
    echo "${prefix}scene_api_test: Image line missing: $want" >&2
    cat "img--vm.txt" >&2
    fail=1
  fi
done
# raylib's own log lines must not reach a script's stdout (they go to stderr).
if grep -q "INFO:\|WARNING:" "img--vm.txt"; then
  echo "${prefix}scene_api_test: raylib logged into stdout:" >&2
  cat "img--vm.txt" >&2
  fail=1
fi
[ $fail -eq 0 ] || exit 1
echo "OK: Scene.Image agrees on both engines, with no display ($(wc -l < img--vm.txt | tr -d ' ') lines)"

for engine in "--vm" "--jit"; do
  if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" scene_alpha.cul > "alpha${engine}.txt" 2> "alpha${engine}.err"; then
    echo "${prefix}scene_api_test: transparency program $engine exited non-zero:" >&2
    cat "alpha${engine}.txt" "alpha${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
if ! diff "alpha--vm.txt" "alpha--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree on transparency:" >&2
  cat diff.txt >&2
  exit 1
fi
for want in "blended: true" "depth kept: true" "order matters: true" "background untouched: true"; do
  if ! grep -qxF "$want" "alpha--vm.txt"; then
    echo "${prefix}scene_api_test: transparency line missing: $want" >&2
    cat "alpha--vm.txt" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
echo "OK: transparency blends, leaves the depth channel alone, and honours order"

for engine in "--vm" "--jit"; do
  if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" scene_mirror.cul > "mirror${engine}.txt" 2> "mirror${engine}.err"; then
    echo "${prefix}scene_api_test: mirror program $engine exited non-zero:" >&2
    cat "mirror${engine}.txt" "mirror${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
if ! diff "mirror--vm.txt" "mirror--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree on the mirror:" >&2
  cat diff.txt >&2
  exit 1
fi
for want in "beacon in the target: true upright: true" \
            "canvas upright as a sprite: true" \
            "plain plate split: true" \
            "mirrored plate swaps: true" \
            "image upright on a box: true sphere: true cylinder: true"; do
  if ! grep -qxF "$want" "mirror--vm.txt"; then
    echo "${prefix}scene_api_test: mirror line missing: $want" >&2
    cat "mirror--vm.txt" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
echo "OK: a second camera renders into a texture, upright, and uv(-1) mirrors it"

for engine in "--vm" "--jit"; do
  if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" scene_lut.cul > "lut${engine}.txt" 2> "lut${engine}.err"; then
    echo "${prefix}scene_api_test: LUT program $engine exited non-zero:" >&2
    cat "lut${engine}.txt" "lut${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
if ! diff "lut--vm.txt" "lut--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree on the LUT:" >&2
  cat diff.txt >&2
  exit 1
fi
for want in "identity lut matches: true" "swap lut swaps: true" \
            "knobs change the frame: true" "post off still draws: true"; do
  if ! grep -qxF "$want" "lut--vm.txt"; then
    echo "${prefix}scene_api_test: LUT line missing: $want" >&2
    cat "lut--vm.txt" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
echo "OK: the LUT grades the frame and the post knobs bind"

for engine in "--vm" "--jit"; do
  if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" scene_grade.cul > "grade${engine}.txt" 2> "grade${engine}.err"; then
    echo "${prefix}scene_api_test: graded sprite program $engine exited non-zero:" >&2
    cat "grade${engine}.txt" "grade${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
if ! diff "grade--vm.txt" "grade--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree on the graded sprite:" >&2
  cat diff.txt >&2
  exit 1
fi
for want in "identity lut leaves the frame: true" "constant lut sets the colour: true" \
            "amount blends halfway: true" "vignette darkens a corner: true" \
            "vignette leaves the centre: true" "same seed same grain: true" \
            "another seed another grain: true" "one grain per texel: true" \
            "grain varies over the texels: true" "grain is the same on every channel: true" \
            "the overlay after it keeps its colour: true"; do
  if ! grep -qxF "$want" "grade--vm.txt"; then
    echo "${prefix}scene_api_test: graded sprite line missing: $want" >&2
    cat "grade--vm.txt" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1
echo "OK: a sprite takes a LUT, a vignette and a seeded per-texel grain"

# A supersampled render target: a plate edge inside a pixel comes out grey at 2x
# and 4x (white or black at 1x), and a mipmapped texture keeps the output's
# level at any factor (bilinear picks one level; trilinear would blend two).
# One plate and camera for each, 100 units apart.
cat > scene_tss.cul <<'EOS'
let view = Scene.View.new(160, 120, "scene tss")
view.background(0, 0, 0)
view.post_process(false)
fn err(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
let white = view.add_material().rgb(255, 255, 255).unlit()
view.add_box(20.0, 40.0, 0.1).move(-9.375, 0.0, 0.0).material(white)
mut tex_levels = []
mut side = 64
for c in [[255, 0, 0], [0, 255, 0], [0, 0, 255], [255, 255, 0], [0, 255, 255], [255, 0, 255], [255, 255, 255]] {
  tex_levels.push(Scene.Image.new(side, side).rect(0, 0, side, side, c[0], c[1], c[2]))
  side = Math.max(1, side / 2)
}
let mips = view.add_material().texture(view.texture_mips(tex_levels).filter("bilinear")).unlit()
view.add_box(20.0, 20.0, 0.01).move(100.0, 0.0, 0.0).material(mips)
let edges = [view.render_target(16, 16), view.render_target(16, 16, supersample: 2), view.render_target(16, 16, supersample: 4)]
let levels = [view.render_target(16, 16), view.render_target(16, 16, supersample: 2), view.render_target(16, 16, supersample: 4)]
for t in edges { view.render_to(t, 0.0, 0.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 90.0) }
for t in levels { view.render_to(t, 100.0, 0.0, 10.0, 100.0, 0.0, 0.0, 0.0, 1.0, 0.0, 90.0) }
view.begin_2d()
for i in 0..3 {
  view.sprite(edges[i], 20.0 * i, 0.0, 16.0, 16.0)
  view.sprite(levels[i], 20.0 * i, 20.0, 16.0, 16.0)
}
view.screenshot("tss.png")
view.present()
let default_target = view.render_target(8, 4)
let bad_zero = err(fn () { view.render_target(16, 16, supersample: 0) })
let bad_five = err(fn () { view.render_target(16, 16, supersample: 5) })
let bad_scale = err(fn () { view.render_target(16, 16, line_scale: 0.0) })
let bad_size = err(fn () { view.render_target(1 << 16, 1 << 16, supersample: 2) })
# The window's 2x with the post pass off: the same edge, half a pixel into
# pixel 80 (120 pixels span 150 units at 10), is averaged down too, not one
# of the pixel's samples taken (whichever the GPU's rounding picked)
view.camera(0.0, 0.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 360.0 * Math.atan(7.5) / Math.pi)
view.render_3d()
view.screenshot("tss_window.png")
view.present()
view.drop()

Canvas.init(160, 120)
Canvas.Sprite.from_png(FS.read("tss.png")).draw(0, 0)
fn grey_at(i, x) { Canvas.get_pixel(20 * i + x, 8) & 255 }
fn level_at(i) {
  let v = Canvas.get_pixel(20 * i + 8, 28)
  [v & 255, (v >> 8) & 255, (v >> 16) & 255]
}
println("a 4x target is {edges[2].width()}x{edges[2].height()} to its readers: {edges[2].width() == 16.0 && edges[2].height() == 16.0}")
println("1x is the default: {default_target.width() == 8.0 && default_target.height() == 4.0}")
println("1x edge is white or black: {grey_at(0, 8) == 255 && grey_at(0, 9) == 0}")
println("2x and 4x average the edge pixel: {grey_at(1, 8) > 100 && grey_at(1, 8) < 155 && grey_at(2, 8) > 100 && grey_at(2, 8) < 155}")
println("solid inside, empty outside: {grey_at(2, 7) == 255 && grey_at(2, 10) == 0}")
println("level 2 at 1x, 2x and 4x: {level_at(0) == [0, 0, 255] && level_at(1) == [0, 0, 255] && level_at(2) == [0, 0, 255]}")
Canvas.clear(Canvas.rgba(0, 0, 0))
Canvas.Sprite.from_png(FS.read("tss_window.png")).draw(0, 0)
let w_edge = Canvas.get_pixel(80, 60) & 255
println("the window's 2x averages the edge pixel without the post pass: {w_edge > 100 && w_edge < 155 && Canvas.get_pixel(79, 60) & 255 == 255 && Canvas.get_pixel(81, 60) & 255 == 0}")
println(bad_zero)
println(bad_five)
println(bad_scale)
println(bad_size)
EOS

# depth_bias: two 100 km squares on one plane, the marking's turned a quarter
# so its diagonal crosses the ground's (the same surface from other vertices),
# the ground drawn last. The turn is in the marking's vertices, not a yaw of its
# node: a 50 km vertex turned by a matrix of its own rounds apart from the
# ground by more than the bias (as GL lets it), by each GPU's own amount. Only the bias keeps the marking in front: overhead from
# 30 m and 40 km, 40 km off from 1 km up, a 2 m eye 300 m short of its aim,
# each a few frames apart, into a 4x target and the 4x window. With the bias
# taken off again, the ground shows through.
cat > scene_bias.cul <<'EOS'
let view = Scene.View.new(64, 48, "scene bias")
view.background(0, 0, 0)
view.post_process(false)
view.supersample(4)
view.clip_planes(1.0, 200000.0)
let red = view.add_material().rgb(255, 0, 0).unlit()
let green = view.add_material().rgb(0, 255, 0).unlit().depth_bias(-1.0, -4.0)
view.add_plane(100000.0, 100000.0).material(red).order(1)
# view.add_plane(100000.0, 100000.0).yaw(90.0), its vertices turned here
let marking = view.add_mesh().material(green)
for (x, z) in [(-50000.0, 50000.0), (-50000.0, -50000.0), (50000.0, 50000.0), (50000.0, -50000.0)] {
  marking.vertex_uv(x, 0.0, z, 0.0, 1.0, 0.0, 0.0, 0.0)
}
marking.tri(2, 1, 0)
marking.tri(2, 3, 1)
marking.build()
let shots = [
  [0.0, 30.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 60.0],
  [0.0, 40000.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 60.0],
  [0.0, 1000.0, 40000.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 10.0],
  [0.0, 2.0, 300.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 30.0],
]
let target = view.render_target(16, 16, supersample: 4)
Canvas.init(64, 48)
# [red, green] pixels in the window's top-left w x h
fn counts(w, h) {
  view.screenshot("bias.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("bias.png")).draw(0, 0)
  mut r = 0
  mut g = 0
  for y in 0..h {
    for x in 0..w {
      let v = Canvas.get_pixel(x, y)
      r += 1 if (v & 255) > 0
      g += 1 if ((v >> 8) & 255) > 0
    }
  }
  [r, g]
}
# every shot, k frames apart: [red, green] summed over the target and the window
fn sweep(frames) {
  mut total = [0, 0]
  for s in shots {
    for k in 0..frames {
      let d = k * 0.37
      let eye = [s[0] + d, s[1] + d * 0.03, s[2] + d * 1.4]
      let aim = [s[3] + d * 3.0, s[4], s[5] + d * 2.0]
      view.render_to(target, eye[0], eye[1], eye[2], aim[0], aim[1], aim[2], s[6], s[7], s[8], s[9])
      view.begin_2d()
      view.sprite(target, 0.0, 0.0, 16.0, 16.0)
      let t = counts(16, 16)
      view.camera(eye[0], eye[1], eye[2], aim[0], aim[1], aim[2], s[6], s[7], s[8], s[9])
      view.render_3d()
      let w = counts(64, 48)
      total = [total[0] + t[0] + w[0], total[1] + t[1] + w[1]]
    }
  }
  total
}
let biased = sweep(6)
println("biased: the marking only: {biased[0] == 0 && biased[1] > 0}")
green.depth_bias(0.0, 0.0)
let plain = sweep(1)
println("unbiased: the ground shows through: {plain[0] > 0}")
view.drop()
EOS

# Depth far from a node's origin: a green wall 0.15 m in front of a red one,
# each a mesh whose corners lie 70 km from its node, seen from 330 to 680 m
# off, a way round it a few frames long, into the 4x window: no red ever
# shows. With the green one taken away, the red does.
cat > scene_far.cul <<'EOS'
let view = Scene.View.new(64, 48, "scene far")
view.background(0, 0, 0)
view.post_process(false)
view.supersample(4)
view.clip_planes(2.0, 120000.0)
let (cx, cy, cz) = (-40175.67, 230.0, -58590.49)
let wall = |r, g, back| {
  let m = view.add_mesh().material(view.add_material().rgb(r, g, 0).unlit())
  for (x, y) in [(-18.0, -8.0), (18.0, -8.0), (18.0, 8.0), (-18.0, 8.0)] {
    m.vertex_uv(cx + x, cy + y, cz - back, 0.0, 0.0, 1.0, 0.0, 0.0)
  }
  m.tri(0, 1, 2)
  m.tri(0, 2, 3)
  m.build()
}
wall(255, 0, 0.15)
let front = wall(0, 255, 0.0)
Canvas.init(64, 48)
# [red, green] pixels of the window over the way round
fn counts() {
  mut r = 0
  mut g = 0
  for k in 0..24 {
    let far = 680.0 - 350.0 * k / 23.0
    let turn = -0.7 + 1.4 * k / 23.0
    view.camera(
      cx + far * Math.sin(turn), cy + far * 0.25, cz + far * Math.cos(turn),
      cx, cy, cz, 0.0, 1.0, 0.0, 6.0,
    )
    view.render_3d()
    view.screenshot("far.png")
    view.present()
    Canvas.clear(Canvas.rgba(0, 0, 0))
    Canvas.Sprite.from_png(FS.read("far.png")).draw(0, 0)
    # inside the walls' edges, where a pixel may hold some of both
    for y in 22..26 {
      for x in 28..36 {
        let v = Canvas.get_pixel(x, y)
        r += 1 if (v & 255) > 0
        g += 1 if ((v >> 8) & 255) > 0
      }
    }
  }
  [r, g]
}
let both = counts()
println("far from the origin: the wall in front only: {both[0] == 0 && both[1] == 24 * 32}")
front.hide()
let bare = counts()
println("without it, the one behind: {bare[0] == 24 * 32 && bare[1] == 0}")
view.drop()
EOS

# The lens shift: a 64 x 48 picture shifted is the part that far right and up of
# a 96 x 72 one of the same camera and scale, whatever is in it: solids that
# only the shifted one reaches (so the cull follows), a billboard, lines, a lit
# surface that mirrors the sky. The window's camera shifts alike, and a later
# one without a shift is back at the middle. The few pixels let differ are edges
# a GPU may round either way.
cat > scene_shift.cul <<'EOS'
let view = Scene.View.new(200, 144, "scene shift")
view.background(10, 20, 30)
view.post_process(false)
view.supersample(1)
view.sky(40, 90, 200, 220, 210, 190, backdrop: false)
view.fog(5.0, 60.0, 90, 110, 130)
let flat = |r, g, b| view.add_material().rgb(r, g, b).unlit()
# across the whole picture, at its corners and in its middle
for i in 0..9 {
  for j in 0..7 {
    view.add_box(2.0, 3.0, 2.0)
      .move(-24.0 + 6.0 * i, -18.0 + 6.0 * j, 0.5 * ((i + j) % 3))
      .material(flat(60 + 20 * i, 240 - 30 * j, 40 + 14 * (i + j)))
  }
}
view.add_box(3.0, 6.0, 0.02).move(15.0, 9.0, 1.0).billboard().material(flat(255, 0, 255))
view.add_box(3.0, 6.0, 0.02).move(-13.0, -9.0, 1.0).billboard().material(flat(255, 255, 0))
view.add_lines(3.0).material(flat(255, 255, 255)).segment(-24.0, -15.0, 1.0, 24.0, 15.0, 1.0).build()
view.add_plane(90.0, 90.0).move(0.0, -16.0, 0.0).material(view.add_material().rgb(40, 80, 90).reflect_sky(0.1, 1.0))
let WHOLE = 360.0 * Math.atan(1.5) / Math.pi   # the field of 72 rows where 48 have 90
let whole = view.render_target(96, 72)
let part = view.render_target(64, 48)
Canvas.init(200, 144)
fn shot(path) {
  view.screenshot(path)
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read(path)).draw(0, 0)
}
fn pixels(left, w, h) {
  iota(h).flat_map(|y| iota(w).map(|x| Canvas.get_pixel(left + x, y) & 0xffffff))
}
# how many of the part's pixels are not the whole's `dx` right and `dy` down of
# its middle
fn apart(dx, dy) {
  mut n = 0
  for y in 0..48 {
    for x in 0..64 {
      let (a, b) = (Canvas.get_pixel(100 + x, y), Canvas.get_pixel(16 + dx + x, 12 + dy + y))
      let far = [0, 8, 16].any(|k| Math.abs(((a >> k) & 255) - ((b >> k) & 255)) > 2)
      n += 1 if far
    }
  }
  n
}
# tilted and rolled a little, as a flight's is
let CAMERA = [1.0, 1.5, 12.0, 0.4, 0.0, 0.0, 0.1, 1.0, 0.0]
view.render_to(whole, *CAMERA, WHOLE)
fn draw(shift) {
  view.render_to(part, *CAMERA, 90.0, **shift)
  view.begin_2d()
  view.sprite(whole, 0.0, 0.0, 96.0, 72.0)
  view.sprite(part, 100.0, 0.0, 64.0, 48.0)
  shot("shift.png")
}
draw({})
let middle = apart(0, 0)
let plain = pixels(100, 64, 48)
draw({shift_x: 0.0, shift_y: 0.0})
let zero = pixels(100, 64, 48)
println("no shift is the middle, 0 none: {middle < 12} {zero == plain}")
let ways = [(0.25, 0.25, 16, -12), (-0.25, -0.25, -16, 12), (0.125, -0.125, 8, 6), (0.0, 0.25, 0, -12)]
let off = ways.map(|(shift_x, shift_y, dx, dy)| {
  draw({shift_x, shift_y})
  (apart(dx, dy), apart(0, 0))
})
println("shifted, the part right and up: {off.all(|(there, middle)| there < 12 && middle > 300)}")
let same = view.render_target(200, 144)
# how many of the window's pixels are not those of a target of its size (drawn
# after it, by the same shadows)
fn window_apart(shift) {
  view.camera(*CAMERA, 70.0, **shift)
  view.render_3d()
  shot("shift_window.png")
  let got = pixels(0, 200, 144)
  view.render_to(same, *CAMERA, 70.0, **shift)
  view.begin_2d()
  view.sprite(same, 0.0, 0.0, 200.0, 144.0)
  shot("shift_target.png")
  let want = pixels(0, 200, 144)
  iota(got.size()).filter(|i| got[i] != want[i]).size()
}
let shifted = window_apart({shift_x: 0.2, shift_y: 0.3})
let back = window_apart({})
println("the window's camera shifts alike, and is back: {shifted < 60} {back < 60}")
# The shadows are the picture's, not the target's: ground seen from straight
# above, 60 m aside by the shift, has the edge of a shadow as crisp as under
# the camera. All a kilometre off from the rest.
view.fog(1.0e6, 2.0e6, 0, 0, 0)
view.sun(-1.0, -1.0, 0.0, 1.0, 255, 255, 255)
view.ambient(0.2, 255, 255, 255)
let ground = view.add_material().rgb(200, 200, 200)
view.add_plane(400.0, 400.0).move(1000.0, 0.0, 0.0).material(ground)
view.add_box(1.0, 6.0, 40.0).move(1005.5, 3.0, -60.0).material(ground)
fn from_above(z, shift) {
  view.camera(1000.0, 20.0, z, 1000.0, 0.0, z, 0.0, 0.0, -1.0, 10.0, **shift)
  view.render_3d()
  shot("shift_shadow.png")
  pixels(0, 200, 144).map(|c| c & 255)
}
let under = from_above(-60.0, {})
let aside = from_above(0.0, {shift_y: 60.0 / (40.0 * Math.tan(5.0 * Math.pi / 180.0))})
let blurred = iota(under.size()).filter(|i| Math.abs(under[i] - aside[i]) > 20).size()
println("a shadow falls, as crisp aside: {under.max() - under.min() > 60} {blurred < 60}")
view.drop()
EOS

# distance_fade: two coplanar squares seen from 100 above, the near level
# fading out from 115 to 135 and the far one in, a pair with the distances
# swapped. At 1x every pixel is wholly one or the other (none empty, so the
# pair keeps each pixel once); at 4x the far one's share is the distance's
# place in the band, an output pixel averaging all sixteen thresholds.
cat > scene_fade.cul <<'EOS'
let view = Scene.View.new(80, 40, "scene fade")
view.background(0, 0, 0)
view.post_process(false)
view.supersample(1)
let near = view.add_material().rgb(255, 0, 0).unlit().distance_fade(135.0, 115.0)
let far = view.add_material().rgb(0, 255, 0).unlit().distance_fade(115.0, 135.0)
view.add_plane(1000.0, 1000.0).material(near)
let far_node = view.add_plane(1000.0, 1000.0).material(far)
let plain = view.render_target(32, 32)
let fine = view.render_target(32, 32, supersample: 4)
Canvas.init(80, 40)
fn shoot() {
  for t in [plain, fine] { view.render_to(t, 0.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 90.0) }
  view.begin_2d()
  view.sprite(plain, 0.0, 0.0, 32.0, 32.0)
  view.sprite(fine, 40.0, 0.0, 32.0, 32.0)
  view.screenshot("fade.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("fade.png")).draw(0, 0)
}
fn rgb(x, y) {
  let v = Canvas.get_pixel(x, y)
  [v & 255, (v >> 8) & 255, (v >> 16) & 255]
}
# the distance from the eye to the middle of pixel (x, y) of a target
fn dist(x, y) {
  let (u, v) = ((x + 0.5) / 16.0 - 1.0, (y + 0.5) / 16.0 - 1.0)
  100.0 * Math.sqrt(1.0 + u * u + v * v)
}
let px = iota(32).flat_map(|y| iota(32).map(|x| (x, y)))
shoot()
let whole = px.all(|(x, y)| [[255, 0, 0], [0, 255, 0]].contains(rgb(x, y)))
let banded = px.filter(|(x, y)| dist(x, y) > 115.0 && dist(x, y) < 135.0)
let both = banded.any(|(x, y)| rgb(x, y)[0] == 255) && banded.any(|(x, y)| rgb(x, y)[1] == 255)
println("1x: each pixel wholly one of the pair, both in the band: {whole && both}")
println("near, the first; far, the second: {rgb(56, 16) == [255, 0, 0] && rgb(40, 0) == [0, 255, 0]}")
let share = px.all(|(x, y)| {
  let c = rgb(40 + x, y)
  let want = 255.0 * Math.clamp((dist(x, y) - 115.0) / 20.0, 0.0, 1.0)
  c[0] + c[1] >= 253 && c[0] + c[1] <= 257 && Math.abs(c[1] - want) <= 40.0
})
println("4x: the far one's share is the distance's place in the band: {share}")
far_node.hide()
near.distance_fade(500.0, 500.0)
shoot()
println("equal distances turn it off: {px.all(|(x, y)| rgb(x, y) == [255, 0, 0] && rgb(40 + x, y) == [255, 0, 0])}")
view.drop()
EOS

# alpha_to_coverage: a mesh of white quads seen from 100 above, their vertex
# alpha the share of their pixels kept. At 1x every pixel is wholly kept or
# not; at 4x an output pixel averages all sixteen thresholds, so its grey is
# the alpha. On the left one quad; on the right one over another 10 below,
# both at half: their triangles keep pixels apart, so the two cover more than
# one, as two blended ones would (three quarters on average), and less than
# all. A share under a sixteenth is kept within one triangle too (the top
# left quarter is one), not none of it nor a sixteenth. The surface stays
# opaque: it writes depth, and with the setting off the alpha is not read.
cat > scene_cover.cul <<'EOS'
let view = Scene.View.new(80, 40, "scene cover")
view.background(0, 0, 0)
view.post_process(false)
view.supersample(1)
let mat = view.add_material().rgb(255, 255, 255).unlit().fog(false).alpha_to_coverage()
# a quad from x0 to x1 across, at height y, facing up
fn quad(x0, x1, y) {
  [x0, y, -200.0, x0, y, 200.0, x1, y, 200.0, x1, y, -200.0]
}
let pos = quad(-200.0, 0.0, 0.0) + quad(0.0, 200.0, 0.0) + quad(0.0, 200.0, -10.0)
let idx = iota(3).flat_map(|q| [0, 1, 2, 0, 2, 3].map(|i| 4 * q + i))
fn colours(a) {
  String.pack("u8", iota(12).flat_map(|_| [255, 255, 255, a]))
}
let mesh = view.add_mesh().material(mat)
mesh.load(String.pack("f32", pos), String.pack("u16", idx), colours: colours(128))
let plain = view.render_target(32, 32)
let fine = view.render_target(32, 32, supersample: 4)
Canvas.init(80, 40)
fn shoot() {
  for t in [plain, fine] { view.render_to(t, 0.0, 100.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, -1.0, 90.0) }
  view.begin_2d()
  view.sprite(plain, 0.0, 0.0, 32.0, 32.0)
  view.sprite(fine, 40.0, 0.0, 32.0, 32.0)
  view.screenshot("cover.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("cover.png")).draw(0, 0)
}
let red = |x, y| Canvas.get_pixel(x, y) & 255
# the mean of a target's pixels xs by ys (`at` 0 the 1x one, 40 the 4x),
# 0 to 1
fn region(at, xs, ys) {
  mut (n, sum) = (0, 0)
  for y in ys {
    for x in xs {
      n += 1
      sum += red(at + x, y)
    }
  }
  sum / (255.0 * n)
}
# a target's half, a pixel in from its edges
fn mean(at, left) {
  region(at, left ? 1..15 : 17..31, 1..31)
}
shoot()
let whole = iota(32).all(|y| iota(32).all(|x| [0, 255].contains(red(x, y))))
println("1x: each pixel wholly kept or not, some of each: {whole && mean(0, true) > 0.3 && mean(0, true) < 0.7}")
let (one, two) = (mean(40, true), mean(40, false))
println("4x: half the alpha is half grey: {Math.abs(one - 0.5) < 0.07}")
println("4x: one over another covers more than one, less than all: {two > 0.62 && two < 0.9}")
let levels = [255, 192, 64, 0].map(|a| {
  mesh.load_colours(colours(a))
  shoot()
  Math.abs(mean(40, true) - a / 255.0) < 0.07
})
println("4x: the grey is the alpha, all to none: {levels.all(|ok| ok)}")
mesh.load_colours(colours(8))
shoot()
println("4x: an alpha of 8 is that share within one triangle: {Math.abs(region(40, 0..16, 0..16) - 8.0 / 255.0) < 0.008}")
mat.alpha_to_coverage(false)
shoot()
println("off, the alpha is not read: {mean(0, true) == 1.0 && mean(40, true) == 1.0}")
view.drop()
EOS

# The surface shader is four programs (lit or not, able to drop a fragment or
# not), and a material is drawn by the one that holds only what it asks for.
# A cutout or a distance_fade that drops none of a surface's pixels takes it
# to the program that can, and must leave its picture as it was, lit and
# unlit; the light must still reach the lit ones. Beside the ball, which wears
# a detail texture, stand two boxes that wear none, a lit one and an unlit
# one: a program draws both kinds in one frame, and the GL driver must have
# nothing to say of the sampler the boxes leave unused (Apple's logs one left
# on a unit with no texture).
cat > scene_programs.cul <<'EOS'
let view = Scene.View.new(200, 40, "scene programs")
view.background(0, 0, 0)
view.post_process(false)
view.sun(-0.5, -0.7, -0.5, 1.2, 255, 240, 220)
view.ambient(0.3, 180, 200, 220)
view.fog(2.0, 40.0, 60, 70, 90)
let checks = view.checker(64, 8, 240, 200, 120, 40, 90, 160)
let grain = view.texture(Scene.Image.new(16, 16).fill(128, 128, 128).noise(1, 4.0, 60))
fn base(unlit) {
  view.add_material().rgb(230, 200, 180).texture(checks).pbr(0.3, 0.5)
    .detail(grain, 4.0, 4.0).emissive(10, 0, 20).unlit(unlit)
}
# plain, a cutout no pixel is under, a fade no pixel is in
let mats = [false, true].flat_map(|unlit| [
  base(unlit),
  base(unlit).cutout(0.001),
  base(unlit).distance_fade(10000.0, 9000.0),
])
let ball = view.add_sphere(1.0)
view.add_box(0.3, 0.3, 0.3).move(-1.1, 0.8, 0.0).material(view.add_material().rgb(40, 200, 90))
view.add_box(0.3, 0.3, 0.3).move(1.1, 0.8, 0.0).material(view.add_material().rgb(40, 90, 200).unlit())
let targets = mats.map(|_| view.render_target(32, 32))
Canvas.init(200, 40)
for i, m in mats.enumerate() {
  ball.material(m)
  view.render_to(targets[i], 0.0, 1.0, 3.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 50.0)
}
view.begin_2d()
for i, t in targets.enumerate() {
  view.sprite(t, 33.0 * i, 0.0, 32.0, 32.0)
}
view.screenshot("programs.png")
view.present()
Canvas.clear(Canvas.rgba(0, 0, 0))
Canvas.Sprite.from_png(FS.read("programs.png")).draw(0, 0)
fn picture(i) {
  iota(32).flat_map(|y| iota(32).map(|x| Canvas.get_pixel(33 * i + x, y) & 16777215))
}
let p = iota(6).map(picture)
println("the ball is drawn: {p[0].to_set().size() > 8 && p[3].to_set().size() > 8}")
println("lit: a cutout and a fade that drop nothing leave the picture: {p[1] == p[0] && p[2] == p[0]}")
println("unlit: a cutout and a fade that drop nothing leave the picture: {p[4] == p[3] && p[5] == p[3]}")
println("the light reaches the lit one only: {p[0] != p[3]}")
view.drop()
EOS

# 3D lines: a width in the output's pixels, so a 1-pixel line in a 4x target is
# one pixel's worth of colour in every column wherever it falls between pixels,
# and a diagonal's columns hold steady as it moves (whole-sample coverage made
# one pulse by a fifth). Depth is never tested below the axis, so a light just
# over the ground keeps its width at a grazing angle while an edge coming down
# across a light hides it by parts, and a line's depth_bias counts the
# slope of the surface under it, so it stays over a biased runway. Also the
# material, the near-plane cut, the dot, fog, the distance fade, the window's
# own pass, and the refusals.
cat > scene_lines.cul <<'EOS'
let view = Scene.View.new(64, 48, "scene lines")
view.background(0, 0, 0)
view.post_process(false)
view.clip_planes(1.0, 10000.0)
fn err(f) {
  try {
    f()
    'accepted'
  } catch e {
    "{e.kind}: {e.message}"
  }
}
Canvas.init(64, 48)
# Show `tex` 1:1 at the window's top-left and read it back; or the window as
# render_3d() drew it when `tex` is nil.
fn shot(tex) {
  if tex != nil {
    view.begin_2d()
    view.sprite(tex, 0.0, 0.0, tex.width(), tex.height())
  }
  view.screenshot("lines.png")
  view.present()
  Canvas.clear(Canvas.rgba(0, 0, 0))
  Canvas.Sprite.from_png(FS.read("lines.png")).draw(0, 0)
}
# channel c (0 red, 1 green, 2 blue) of a pixel the last shot read
fn at(x, y, c) { (Canvas.get_pixel(x, y) >> (8 * c)) & 255 }
# the channel summed down each column of the w x h top-left
fn columns(w, h, c) {
  mut out = []
  for x in 0..w {
    mut s = 0
    for y in 0..h { s += at(x, y, c) }
    out.push(s)
  }
  out
}
fn total(w, h, c) {
  mut n = 0
  for y in 0..h {
    for x in 0..w { n += at(x, y, c) }
  }
  n
}
fn lit(w, h, c) {
  mut n = 0
  for y in 0..h {
    for x in 0..w { n += 1 if at(x, y, c) > 0 }
  }
  n
}
fn eye(t, y) { view.render_to(t, 0.0, y, 0.0, 0.0, y, -10.0, 0.0, 1.0, 0.0, 90.0) }

# A level line across a 16 x 16 target, 10 m ahead, the eye rising by a tenth
# of a pixel a frame: each column sums to one pixel of white at 4x, whatever the
# line's place between two pixels; at 1x no column is left empty.
let level = view.add_lines()
level.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
let t4 = view.render_target(16, 16, supersample: 4)
let t1 = view.render_target(16, 16)
let px = 20.0 / 16.0   # metres a target pixel spans at 10 m with a 90 degree view
mut steady = true
mut whole = true
for k in 0..10 {
  eye(t4, px * k * 0.1)
  shot(t4)
  for s in columns(16, 16, 0) { steady = false if s < 240 || s > 270 }
  eye(t1, px * k * 0.1)
  shot(t1)
  for s in columns(16, 16, 0) { whole = false if s < 250 }
}
println("4x: one pixel's worth a column, at every offset: {steady}")
println("1x: no column is empty: {whole}")
level.hide()

# A diagonal one never breaks, and each column away from the corners holds
# its root-two pixels' worth at every offset.
let diag = view.add_lines()
diag.segment(-100.0, -100.0, -10.0, 100.0, 100.0, -10.0).build()
mut unbroken = true
mut diag_steady = true
for k in 0..10 {
  eye(t4, px * k * 0.13)
  shot(t4)
  let cols = columns(16, 16, 0)
  unbroken = false if cols.contains(0)
  for x in 4..12 { diag_steady = false if cols[x] < 345 || cols[x] > 375 }
}
println("diagonal unbroken: {unbroken} steady: {diag_steady}")
diag.hide()

# Three pixels wide is three pixels' worth.
let wide = view.add_lines(3.0)
wide.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
eye(t4, px * 0.5)
shot(t4)
let w3 = columns(16, 16, 0)
println("width 3: {w3.all(|s| s > 740 && s < 790)}")
wide.hide()

# A target of line_scale 2 counts a line's width in pairs of its pixels: a
# width of 1 is two pixels' worth, as many as a width of 2 in a plain one.
let one = view.add_lines()
one.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
let t4x2 = view.render_target(16, 16, supersample: 4, line_scale: 2.0)
eye(t4x2, px * 0.5)
shot(t4x2)
println("line_scale 2: {columns(16, 16, 0).all(|s| s > 490 && s < 530)}")
one.hide()

# A width in world units is as many pixels as it spans where the line is: two
# pixels' worth 10 m off, one 20 m off, and half a pixel's thinned to a
# pixel as much fainter; a target's line_scale does not touch it.
let near_m = view.add_lines(2.0 * px, world: true)
near_m.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
eye(t4x2, px * 0.5)
shot(t4x2)
let world_near = columns(16, 16, 0).all(|s| s > 490 && s < 530)
near_m.hide()
let far_m = view.add_lines(2.0 * px, world: true)
far_m.segment(-200.0, 0.0, -20.0, 200.0, 0.0, -20.0).build()
eye(t4, px * 0.5)
shot(t4)
let world_far = columns(16, 16, 0).all(|s| s > 240 && s < 270)
far_m.hide()
let thin_m = view.add_lines(0.5 * px, world: true)
thin_m.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
eye(t1, px * 0.3)
shot(t1)
let world_thin = columns(16, 16, 0).all(|s| s > 118 && s < 137)
thin_m.hide()
println("world widths: near {world_near} far {world_far} thin {world_thin}")

# Thinner than a pixel of the target: a pixel wide, as much fainter.
let thin = view.add_lines(0.5)
thin.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
eye(t1, px * 0.3)
shot(t1)
println("half a pixel is half as bright: {columns(16, 16, 0).all(|s| s > 118 && s < 137)}")
thin.hide()

# The segments' colour times the material's; a box in front hides the line.
let red_mat = view.add_material().rgb(255, 0, 0)
let coloured = view.add_lines().material(red_mat)
coloured.color(255, 255, 0).segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
let wall = view.add_box(2.0, 2.0, 0.1).move(-2.5, 0.0, -5.0).material(view.add_material().rgb(0, 0, 255).unlit())
eye(t4, 0.0)
shot(t4)
let reds = columns(16, 16, 0)
let greens = columns(16, 16, 1)
println("material times segment colour: {reds[12] > 240 && greens[12] == 0}")
println("hidden behind a box: {reds[4] == 0 && at(4, 8, 2) > 200}")
# Without the depth test the box hides nothing.
red_mat.depth_test(false)
eye(t4, 0.0)
shot(t4)
println("depth_test(false) shows through: {columns(16, 16, 0)[4] > 240}")
coloured.hide()
wall.hide()

# A line 0.3 m over the ground, 200 m off, from an eye 2 m up: the ground in
# front of it covers the pixels below its axis, and still each column holds one
# pixel's worth at every offset, the depth never being tested below the axis.
let floor = view.add_plane(2000.0, 2000.0).material(view.add_material().rgb(0, 0, 255).unlit())
let low = view.add_lines()
low.segment(-500.0, 0.3, -200.0, 500.0, 0.3, -200.0).build()
mut grazing = true
for k in 0..10 {
  let y = 2.0 + k * 0.004
  view.render_to(t4, 0.0, y, 0.0, 0.0, y - 1.5, -200.0, 0.0, 1.0, 0.0, 10.0)
  shot(t4)
  for s in columns(16, 16, 0) { grazing = false if s < 240 || s > 270 }
}
println("just over the ground, at a grazing angle: {grazing}")
floor.hide()
low.hide()

# A runway drawn over the ground with a depth_bias, seen on a 3-degree
# approach. A centreline lying on it with a stronger bias shows whole, as
# bright as with no surfaces at all; a bar of lights 0.3 m over its near edge,
# with the runway's own bias, is not lost to the seam with the ground.
let grass = view.add_plane(20000.0, 20000.0).material(view.add_material().rgb(0, 0, 255).unlit())
let strip = view.add_plane(45.0, 3000.0).move(0.0, 0.0, -1500.0)
strip.material(view.add_material().rgb(0, 0, 255).unlit().depth_bias(-1.0, -4.0))
let centre = view.add_lines().material(view.add_material().depth_bias(-1.0, -16.0))
centre.segment(0.0, 0.05, 0.0, 0.0, 0.05, -3000.0).build()
let edge = view.add_lines().material(view.add_material().depth_bias(-1.0, -4.0))
edge.segment(-23.0, 0.3, 0.0, 23.0, 0.3, 0.0).build()
let wide_view = view.render_target(64, 64, supersample: 4)
fn approach(k) {
  let d = 1500.0 - 0.37 * k
  let h = d * Math.tan(3.0 * Math.pi / 180.0)
  view.render_to(wide_view, 0.3, h, d, 0.3, 0.0, -600.0, 0.0, 1.0, 0.0, 20.0)
  shot(wide_view)
  total(64, 64, 0)
}
fn approach_sums() {
  mut out = []
  for k in 0..6 { out.push(approach(k)) }
  out
}
edge.hide()
let marked = approach_sums()
edge.show()
centre.hide()
let lit_edge = approach_sums()
grass.hide()
strip.hide()
let bare_edge = approach_sums()
centre.show()
edge.hide()
let bare_marked = approach_sums()
mut whole_mark = true
mut whole_edge = true
for k in 0..6 {
  whole_mark = false if marked[k] < bare_marked[k] * 0.98
  whole_edge = false if lit_edge[k] < bare_edge[k] * 0.98
}
println("a marking on a biased runway shows whole: {whole_mark}")
println("a light on the runway's edge is not lost at the seam: {whole_edge}")
centre.hide()

# A segment from behind the eye to far ahead, on the ground below it: the part
# in front draws, down the middle of the lower half.
let runway = view.add_lines()
runway.segment(0.0, 0.0, 50.0, 0.0, 0.0, -1000.0).build()
view.render_to(t4, 0.0, 2.0, 0.0, 0.0, 2.0, -10.0, 0.0, 1.0, 0.0, 90.0)
shot(t4)
mut mid_rows = 0
for y in 9..16 { mid_rows += 1 if at(7, y, 0) + at(8, y, 0) > 200 }
println("a segment past the eye draws the part in front: {mid_rows == 7 && lit(16, 7, 0) == 0}")
runway.hide()

# Ends that meet draw a square dot of the width: four pixels' worth.
let dot = view.add_lines(2.0)
dot.segment(0.0, 0.0, -10.0, 0.0, 0.0, -10.0).build()
view.render_to(t1, 0.1, 0.1, 0.0, 0.1, 0.1, -10.0, 0.0, 1.0, 0.0, 90.0)
shot(t1)
let dot_sum = total(16, 16, 0)
println("a zero-length segment is a dot: {dot_sum > 980 && dot_sum < 1060}")
dot.hide()

# A dot half a pixel wide in world units is a quarter of a pixel's light (a
# dot's light goes as its width squared), and one four pixels wide bounded
# to two is the two-pixel dot's.
let small = view.add_lines(0.5 * px, world: true)
small.segment(0.0, 0.0, -10.0, 0.0, 0.0, -10.0).build()
view.render_to(t1, 0.1, 0.1, 0.0, 0.1, 0.1, -10.0, 0.0, 1.0, 0.0, 90.0)
shot(t1)
let small_sum = total(16, 16, 0)
small.hide()
let bounded = view.add_lines(4.0 * px, world: true, widest: 2.0)
bounded.segment(0.0, 0.0, -10.0, 0.0, 0.0, -10.0).build()
view.render_to(t1, 0.1, 0.1, 0.0, 0.1, 0.1, -10.0, 0.0, 1.0, 0.0, 90.0)
shot(t1)
let bounded_sum = total(16, 16, 0)
bounded.hide()
# A dot whose ends lie one behind the other on the line of sight, the
# nearer first: a square of the nearer's width, eight pixels, whole on
# both sides.
let deep = view.add_lines(4.0 * px, world: true)
deep.segment(0.0, 0.0, -5.0, 0.0, 0.0, -10.0).build()
view.render_to(t1, 0.0, 0.0, 0.0, 0.0, 0.0, -10.0, 0.0, 1.0, 0.0, 90.0)
shot(t1)
let deep_sum = total(16, 16, 0)
deep.hide()
println("world dots: a quarter {small_sum > 50 && small_sum < 80} bounded {bounded_sum > 980 && bounded_sum < 1060} deep {deep_sum > 15800 && deep_sum < 16800}")

# Dots 8 pixels apart across a target 1920 pixels wide at 4x (7680 samples),
# their centres on pixel corners: each 64-pixel window of the row holds 8, the
# outermost as the centre's. A dot's two ends were projected apart, and a
# compiler that rounded the two differently gave them differences that grew
# with the distance from the centre; where those set the ends' directions
# opposite, the quad collapsed (Mesa's d3d12 lost one dot in five past 2,000
# samples out). The eye is off the origin, as only then is there rounding.
let wide_row = view.render_target(1920, 8, supersample: 4)
let (rx, ry, rz) = (123.45, 1.7, -33.3)
let row_px = 10.0 * Math.tan(Math.pi / 360.0) / 4.0   # metres a pixel 10 m off, 8 pixels to 1 degree
let row = view.add_lines(2.0)
for j in -120..120 {
  let x = rx + (8 * j + 4) * row_px
  row.segment(x, ry, rz - 10.0, x, ry, rz - 10.0)
}
row.build()
view.render_to(wide_row, rx, ry, rz, rx, ry, rz - 10.0, 0.0, 1.0, 0.0, 1.0)
fn row_window(left) {
  view.begin_2d()
  view.sprite(wide_row, -left, 0.0, 1920.0, 8.0)
  shot(nil)
  total(64, 8, 0)
}
let row_centre = row_window(928.0)
mut row_whole = row_centre > 8 * 4 * 200
for left in [0.0, 320.0, 1536.0, 1856.0] {
  let s = row_window(left)
  row_whole = false if s < row_centre * 0.98 || s > row_centre * 1.02
}
println("dots far from the centre of a wide target: {row_whole}")
row.hide()

# A segment 20 m long, all but straight away from the eye (its far end 0.1 mm
# aside), is a dot on the screen: whole in the open, none of it behind a wall
# nearer than both its ends. Carried along a direction that was only the
# rounding's, its depth left the 0..1 of the window on both sides of it, half
# the dot lost and the other half through the wall.
let pole = view.add_lines(2.0)
pole.segment(0.1, 0.1, -20.0, 0.1001, 0.1, -40.0).build()
let pole_eye = || view.render_to(t1, 0.1, 0.1, 0.0, 0.1, 0.1, -10.0, 0.0, 1.0, 0.0, 90.0)
pole_eye()
shot(t1)
let pole_open = total(16, 16, 0)
let pole_wall = view.add_box(20.0, 20.0, 0.1).move(0.0, 0.0, -10.0).material(view.add_material().rgb(0, 0, 255).unlit())
pole_eye()
shot(t1)
let pole_hidden = total(16, 16, 0)
pole.hide()
pole_wall.hide()
println("a segment seen end on: a whole dot {pole_open > 900 && pole_open < 1060}, hidden behind a wall {pole_hidden == 0}")

# One-sided dots: one facing the eye (at z 0) shows, one facing away does not;
# turned half round with their node, the other way about; facing (0, 0, 0)
# after them is both sides again.
let sided = view.add_lines(2.0)
sided.facing(0.0, 0.0, 1.0).segment(-3.0, 0.0, -10.0, -3.0, 0.0, -10.0)
sided.facing(0.0, 0.0, -1.0).segment(3.0, 0.0, -10.0, 3.0, 0.0, -10.0).build()
fn sides() {
  eye(t1, 0.0)
  shot(t1)
  let left = total(8, 16, 0)
  (left, total(16, 16, 0) - left)
}
let (toward, away) = sides()
sided.move(0.0, 0.0, -20.0).yaw(Math.pi)   # the dots back at z -10, swapped and turned
let (turned_left, turned_right) = sides()
sided.hide()
let both = view.add_lines(2.0)
both.facing(0.0, 0.0, -1.0).segment(-3.0, 0.0, -10.0, -3.0, 0.0, -10.0)
both.facing(0.0, 0.0, 0.0).segment(3.0, 0.0, -10.0, 3.0, 0.0, -10.0).build()
let (_, again) = sides()
both.hide()
println("facing: toward the eye {toward > 900}, away {away == 0}, turned with the node {turned_left > 900 && turned_right == 0}, both sides again {again > 900}")

# In one pass, at x -6, -2, 2 and 6 m: a segment added before a node's first
# facing() is two-sided, the next one faces away; a node with no facing,
# turned half round, is two-sided though its +z faces away from the eye; a
# facing (1, 0, 1) on a node stretched 10 times along x turns as a normal
# does (through the normal matrix), to nearly +z, toward the eye, where the
# model's own matrix would turn it to nearly +x, away from it.
let first = view.add_lines(2.0)
first.segment(-6.0, 0.0, -10.0, -6.0, 0.0, -10.0)
first.facing(0.0, 0.0, -1.0).segment(-2.0, 0.0, -10.0, -2.0, 0.0, -10.0).build()
let plain = view.add_lines(2.0)
plain.move(0.0, 0.0, -20.0).yaw(Math.pi)
plain.segment(-2.0, 0.0, -10.0, -2.0, 0.0, -10.0).build()
let stretched = view.add_lines(2.0)
stretched.move(0.0, 0.0, -10.0).scale3(10.0, 1.0, 1.0)
stretched.facing(1.0, 0.0, 1.0).segment(0.6, 0.0, 0.0, 0.6, 0.0, 0.0).build()
eye(t1, 0.0)
shot(t1)
let band = |x0, x1| total(x1, 16, 0) - total(x0, 16, 0)
let (before, after, unfaced, scaled) = (band(0, 5), band(5, 8), band(8, 11), band(11, 16))
first.hide()
plain.hide()
stretched.hide()
println("facing: before the first {before > 900}, after it {after == 0}, a node with none {unfaced > 900}, through a stretch {scaled > 900}")

# Segments added packed draw what the same ones added one by one do: after
# one pushed, each in its colour, one facing away; then, with neither given,
# in the colour and the facing last set.
let dots = [(-3.0, 40, 1.0), (-1.0, 90, -1.0), (1.0, 200, 1.0), (3.0, 250, 0.5)]
fn pushed_first(l) {
  l.color(120, 60, 30).segment(-5.0, 0.0, -10.0, -5.0, 0.0, -10.0)
}
fn picture() {
  eye(t1, 0.0)
  shot(t1)
  iota(16).flat_map(|y| iota(16).flat_map(|x| [at(x, y, 0), at(x, y, 1)]))
}
let one = pushed_first(view.add_lines(2.0))
for (x, r, nz) in dots { one.facing(0.0, 0.0, nz).color(r, 80, 10).segment(x, 0.0, -10.0, x, 1.0, -10.0) }
one.build()
let want = picture()
one.hide()
let ends = String.pack("f32", dots.flat_map(|(x, _, _)| [x, 0.0, -10.0, x, 1.0, -10.0]))
let packed = pushed_first(view.add_lines(2.0)).segments(
  ends,
  colours: String.pack("u8", dots.flat_map(|(_, r, _)| [r, 80, 10, 255])),
  facings: String.pack("f32", dots.flat_map(|(_, _, nz)| [0.0, 0.0, nz])),
)
packed.build()
let got = picture()
packed.hide()
let same = view.add_lines(2.0).color(200, 0, 0).facing(0.0, 0.0, -1.0).segments(ends).build()
let away_all = picture().sum()
same.hide()
let red = view.add_lines(2.0).color(200, 0, 0).segments(ends).build()
eye(t1, 0.0)
shot(t1)
println("segments: as one by one {got == want && want.sum() > 0}, the facing last set {away_all == 0}, the colour last set {total(16, 16, 0) > 0 && total(16, 16, 1) == 0}, {red.vertex_count()} vertices")
red.hide()
fn told(f) {
  try { f(); "no error" } catch e { "{e.kind}: {e.message}" }
}
let none = view.add_lines()
println(told(|| none.segments("abc")))
println(told(|| none.segments(ends, colours: "abc")))
println(told(|| none.segments(ends, facings: "abc")))
println(told(|| none.segments(ends, facings: String.pack("f32", dots.flat_map(|_| [0.0, Math.inf, 0.0])))))
println("refused adds none: {none.vertex_count()}")

# A light 10 m off, under the lower edge of a wall 5 m off, the edge coming
# down across it a third of a sample at a time: above its axis it is tested at
# its own pixels, so it goes through partly hidden, where testing at the axis
# alone hid all of it at once as the edge passed its centre.
let lamp = view.add_lines()
lamp.segment(0.0, 0.0, -10.0, 0.0, 0.0, -10.0).build()
let eave = view.add_box(20.0, 4.0, 0.1).material(view.add_material().rgb(0, 0, 255).unlit())
eave.move(0.0, 10.0, -5.0)
eye(t4, 0.0)
shot(t4)
let lamp_full = total(16, 16, 0)
mut partly = 0
mut falling = true
mut last = lamp_full
for k in 0..21 {
  eave.move(0.0, 2.5 - 0.05 * k, -5.0)   # its lower edge from 0.5 m to -0.5 m
  eye(t4, 0.0)
  shot(t4)
  let s = total(16, 16, 0)
  partly += 1 if s > lamp_full * 0.1 && s < lamp_full * 0.9
  falling = false if s > last + 3
  last = s
}
println("an edge coming down hides a light by parts: {partly >= 2 && falling && last == 0}")
lamp.hide()
eave.hide()

# Fog reaches a line as it reaches a surface.
let fogged = view.add_lines()
fogged.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
view.fog(1.0, 5.0, 0, 255, 0)
eye(t4, 0.0)
shot(t4)
println("fog reaches a line: {columns(16, 16, 0)[8] < 10 && columns(16, 16, 1)[8] > 240}")
view.fog(1.0e9, 2.0e9, 0, 0, 0)
fogged.hide()

# distance_fade reaches a line as it reaches a surface, by the distance to the
# point of the segment a pixel lies beside: a level line 10 m off fading in
# from 12 m to 13 m is gone where it passes nearer than 12 m (the middle ten
# columns) and whole past 13 m (the two outer ones). Swapped, the other way
# round; equal, the whole line. A dot 10 m off and one 30 m off in one node
# are told apart by their own distances.
let faded = view.add_material().distance_fade(12.0, 13.0)
let banded = view.add_lines().material(faded)
banded.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
fn band() {
  eye(t4, 0.0)
  shot(t4)
  let c = columns(16, 16, 0)
  (c[0] > 200 && c[15] > 200, iota(10).all(|i| c[3 + i] == 0),
   c[0] == 0 && c[15] == 0, iota(10).all(|i| c[3 + i] > 200))
}
let (outer_in, middle_out, _, _) = band()
faded.distance_fade(13.0, 12.0)
let (_, _, outer_out, middle_in) = band()
faded.distance_fade(12.0, 12.0)
let (outer_eq, _, _, middle_eq) = band()
println("distance_fade on a line: fading in {outer_in && middle_out}, fading out {outer_out && middle_in}, equal {outer_eq && middle_eq}")
banded.hide()
let dots = view.add_lines(2.0).material(faded)
dots.segment(-3.0, 0.0, -10.0, -3.0, 0.0, -10.0).segment(9.0, 0.0, -30.0, 9.0, 0.0, -30.0).build()
fn halves() {
  eye(t1, 0.0)
  shot(t1)
  let left = total(8, 16, 0)
  (left, total(16, 16, 0) - left)
}
faded.distance_fade(20.0, 21.0)
let (near_in, far_in) = halves()
faded.distance_fade(21.0, 20.0)
let (near_out, far_out) = halves()
println("dots by their own distance: the far one fading in {near_in == 0 && far_in > 900}, the near one fading out {near_out > 900 && far_out == 0}")
dots.hide()

# A surface drawn between two lines: a blue box 5 m off over the left half,
# then a line 10 m off, a green plate 8 m off over all but the right quarter,
# and a line 9 m off, in that order. The plate is tested against the depth the
# first line read, so the box hides it; the second line reads the depth the
# plate wrote, so the plate hides it; past the plate both lines show.
let unlit = fn (r, g, b) { view.add_material().rgb(r, g, b).unlit() }
let front = view.add_box(10.0, 20.0, 0.1).move(-5.0, 0.0, -5.0).material(unlit(0, 0, 255))
let first = view.add_lines().order(1)
first.segment(-100.0, 2.5, -10.0, 100.0, 2.5, -10.0).build()
let plate = view.add_box(12.0, 40.0, 0.1).move(-2.0, 0.0, -8.0).material(unlit(0, 255, 0)).order(2)
let second = view.add_lines().order(3)
second.segment(-100.0, -1.5, -9.0, 100.0, -1.5, -9.0).build()
eye(t4, 0.0)
shot(t4)
let (r, g) = (columns(16, 16, 0), columns(16, 16, 1))
mut boxed = true
mut plated = true
mut bare = true
for x in 1..7 { boxed = false if r[x] != 0 || g[x] != 0 || at(x, 8, 2) < 200 }
for x in 9..11 { plated = false if r[x] != 0 || at(x, 8, 1) < 200 }
# two lines' worth of red
for x in 13..15 { bare = false if r[x] < 480 || r[x] > 540 }
println("a surface between two lines: the box hides it {boxed}, it hides the line after it {plated}, both lines past it {bare}")
front.hide()
first.hide()
plate.hide()
second.hide()

# The depth a line is tested against is its target's own: a line shown in a
# 2048 x 2048 target takes no second depth buffer of that size, which is 16 MB.
# A box is drawn before and after, so the target's own buffers are in both.
let big = view.render_target(2048, 2048)
let drawn = view.add_box(1.0, 1.0, 1.0).move(0.0, 5.0, -10.0)
let seen = view.add_lines()
seen.segment(-100.0, 0.0, -10.0, 100.0, 0.0, -10.0).build()
seen.hide()
fn held() {
  for _ in 0..3 {
    eye(big, 0.0)
    view.begin_2d()
    view.present()
  }
  Sys.memory_footprint()
}
let without = held()
seen.show()
println("a line's depth is its target's own: {held() - without < 8 * 1_048_576}")
seen.hide()
drawn.hide()

# The window's own pass counts pixels of the window, at its supersample: about
# one pixel's worth a column (the window's downsample is one bilinear tap, not
# a box, so not exactly one), where a width left in the target's pixels would
# be a quarter of that and one scaled twice four times it.
let across = view.add_lines()
across.segment(-1000.0, 0.0, -10.0, 1000.0, 0.0, -10.0).build()
view.supersample(4)
view.camera(0.0, 0.03, 0.0, 0.0, 0.03, -10.0, 0.0, 1.0, 0.0, 90.0)
view.render_3d()
shot(nil)
println("render_3d: about one window pixel a column: {columns(64, 48, 0).all(|s| s > 128 && s < 510)}")
across.hide()

# Ends before and after build(); a segment on a mesh is refused.
let counted = view.add_lines()
counted.segment(0.0, 0.0, 0.0, 1.0, 0.0, 0.0).segment(0.0, 1.0, 0.0, 1.0, 1.0, 0.0)
let before = counted.vertex_count()
counted.build()
println("ends {before} then {counted.vertex_count()}")
let mesh = view.add_mesh().segment(0.0, 0.0, 0.0, 1.0, 0.0, 0.0)
println("a mesh takes no segment: {mesh.vertex_count()}")
println(err(fn () { view.add_lines(0.0) }))
println(err(fn () { view.add_box(1.0, 1.0, 1.0).add_lines(-1.0) }))
println(err(fn () { view.add_lines(0.0, world: true) }))
println(err(fn () { view.add_lines(1.0, world: true, widest: -1.0) }))
println(err(fn () { view.add_lines(1.0, widest: 2.0) }))
view.drop()
EOS

# A detail texture: a 2 x 2 checker of 192 and 64 repeated 8 times across a
# plate that fills a 64 x 64 target, so a cell is 4 pixels, over a grey 100
# texture whose left half is water (alpha 255) and right half land (alpha 0).
# Each plate stands 100 m from the last, a camera 10 m in front of each. The
# target keeps the coverage in its alpha, so where the texture's alpha is
# coverage the land shows the black behind the sprite.
cat > scene_detail.cul <<'EOS'
let view = Scene.View.new(64, 64, "scene detail")
view.background(0, 0, 0)
view.post_process(false)
Canvas.init(64, 64)
let target = view.render_target(64, 64)
# plate `i` as the target shows it, read back into the Canvas
fn shot(i) {
  let x = 100.0 * i
  view.render_to(target, x, 0.0, 10.0, x, 0.0, 0.0, 0.0, 1.0, 0.0, 90.0)
  view.begin_2d()
  view.sprite(target, 0.0, 0.0, 64.0, 64.0)
  view.screenshot("detail.png")
  view.present()
  Canvas.Sprite.from_png(FS.read("detail.png")).draw(0, 0)
}
# the red channel of a pixel, across row 30
fn at(x) { Canvas.get_pixel(x, 30) & 255 }
fn near(a, b) { Math.abs(a - b) <= 1 }
# Each water pixel is 100 + 32 in a light cell and 100 - 32 in a dark one,
# in the phase `light0` gives cell 0.
fn checkered(xs, light0) {
  xs.all(|x| near(at(x), (x / 4 % 2 == 0) == light0 ? 132 : 68))
}
let left = range(0, 32).collect()
let right = range(32, 64).collect()
let image = Scene.Image.new(16, 16).fill(100, 100, 100).rect(8, 0, 8, 16, 100, 100, 100, 0)
let base = view.texture(image, false, false).filter("point")
let sharp = view.checker(2, 2, 192, 192, 192, 64, 64, 64).filter("point")
let averaged = view.checker(2, 2, 192, 192, 192, 64, 64, 64).filter("trilinear")
fn plate(i, mat) { view.add_box(20.0, 20.0, 0.01).move(100.0 * i, 0.0, 0.0).material(mat) }
fn water(tex, n) {
  view.add_material().unlit().texture(base).detail(tex, n, n, strength: 0.5, masked: true)
}
plate(0, water(sharp, 8.0))
plate(1, water(sharp, 8.0).uv(-1.0, 1.0, 1.0, 0.0))
plate(2, water(averaged, 512.0))
plate(3, water(sharp, 8.0).cutout(0.5))
plate(4, view.add_material().unlit().texture(base).cutout(0.5))
plate(5, water(sharp, 8.0).detail(nil, 8.0, 8.0).cutout(0.5))
plate(6, view.add_material().texture(base).detail(sharp, 8.0, 8.0, strength: 0.5))

shot(0)
let light0 = at(0) > 100
println("8 repeats on the water: {checkered(left, light0)}")
println("the land keeps its colour: {right.all(|x| at(x) == 100)}")
println("the water's mean is the texture's: {near(left.map(at).sum() / 32, 100)}")
shot(1)
println("uv() moves the texture, not the detail: {checkered(right, light0) && left.all(|x| at(x) == 100)}")
shot(2)
println("far, the mean is unchanged: {left.all(|x| near(at(x), 100)) && right.all(|x| at(x) == 100)}")
shot(3)
println("masked, alpha is no longer coverage, cutout or not: {right.all(|x| at(x) == 100)}")
shot(4)
println("without a detail texture, alpha is coverage: {left.all(|x| at(x) == 100) && right.all(|x| at(x) == 0)}")
shot(5)
println("nil removes it: {left.all(|x| at(x) == 100) && right.all(|x| at(x) == 0)}")
shot(6)
println("lit too: {at(1) != at(5) && at(1) == at(9) && at(5) == at(13)}")
view.drop()
EOS

# A queued 2D draw names its texture or font atlas by GPU id until the frame is
# presented, so a handle the script lets go of first must stay alive: the next
# canvases take the freed ids, and the sprite and the text would show them.
{
  echo "let ttf = \"$TTF\""
  cat <<'EOS'
let view = Scene.View.new(160, 120, "scene life")
view.background(0, 0, 0)
fn draw_sprite() {
  let c = view.canvas(16, 16)
  view.rect(0.0, 0.0, 16.0, 16.0, 255, 0, 0)
  view.canvas_end()
  view.sprite(c, 10.0, 10.0, 32.0, 32.0)
}
fn draw_text() {
  let f = view.font_bytes(FS.read(ttf), 40, "M")
  view.text("M", 80.0, 10.0, 40, 255, 255, 255, font: f)
}
view.begin_2d()
draw_sprite()
draw_text()
let t1 = view.canvas(16, 16)
view.rect(0.0, 0.0, 16.0, 16.0, 0, 0, 255)
view.canvas_end()
let t2 = view.canvas(16, 16)
view.rect(0.0, 0.0, 16.0, 16.0, 0, 0, 255)
view.canvas_end()
view.screenshot("life.png")
view.present()
view.drop()

Canvas.init(160, 120)
Canvas.Sprite.from_png(FS.read("life.png")).draw(0, 0)
let v = Canvas.get_pixel(26, 26)
println("a sprite outlives its handle: {(v & 255) > 200 && ((v >> 8) & 255) < 60 && ((v >> 16) & 255) < 60}")
mut white = 0
for y in 10..50 {
  for x in 80..120 {
    let p = Canvas.get_pixel(x, y)
    if (p & 255) > 200 && ((p >> 8) & 255) > 200 && ((p >> 16) & 255) > 200 { white += 1 }
  }
}
println("text outlives its font: {white > 100}")
EOS
} > scene_life.cul

# The built-in font is drawn by DrawText's rule: a size under 10 at 10, the
# spacing the size's whole tenths. text_width must measure by the same rule, so
# a right-aligned HUD label ends where it was aimed: the ink of "HMH" (whose H
# is inked to both edges of its cell) spans the measured width, to within the
# fraction a 1.5x glyph leaves at its edge. 10 and 20 are the sizes the rule
# leaves as asked; 8, 15 and 25 are the ones it does not.
cat > scene_textw.cul <<'EOS'
let view = Scene.View.new(200, 120, "scene textw")
view.background(0, 0, 0)
let sizes = [8, 10, 15, 20, 25]
view.begin_2d()
for i, z in sizes.enumerate() {
  view.text("HMH", 10.0, 4.0 + 22.0 * i, z, 255, 255, 255)
}
view.screenshot("textw.png")
view.present()
let widths = sizes.map(|z| view.text_width("HMH", z))
let heights = sizes.map(|z| view.text_height("HMH", z))
view.drop()

Canvas.init(200, 120)
Canvas.Sprite.from_png(FS.read("textw.png")).draw(0, 0)
for i, z in sizes.enumerate() {
  mut lo = 200
  mut hi = -1
  for y in 4 + 22 * i..4 + 22 * i + 20 {
    for x in 0..200 {
      if (Canvas.get_pixel(x, y) & 255) > 128 {
        lo = Math.min(lo, x)
        hi = Math.max(hi, x)
      }
    }
  }
  println("size {z}: the ink spans text_width: {Math.abs(hi - lo + 1 - widths[i]) < 1.0}")
  println("size {z}: text_height is the drawn size: {heights[i] == Math.max(z, 10)}")
}
EOS

# pass_triangles: square grids of 64,800 triangles (32 on the Mac), each at a
# height of its own (no two surfaces tie in depth), seen from above at an angle
# in a 3840 x 2160 target: one grid alone, then all of them a grid a pass, then
# all in one pass. The last two pictures are the same to the byte. The Mac's
# GPU sorts a pass's triangles into tiles in memory its driver may keep at the
# largest pass: the split holds little more than the one grid does, 19 to 62
# MB, where all in one pass can hold 138 to 158 (M1 Pro). It need not: in a
# window of four samples a pixel it mostly holds what the split does, so the
# two are not compared. That memory never shrinks, so the least is drawn first.
# Linux's resident set counts no such memory.
cat > scene_passes.cul <<'EOS'
let view = Scene.View.new(64, 48, "scene passes")
view.background(0, 0, 0)
let target = view.render_target(960, 540, supersample: 4)
let mac = FS.exists("/System/Library/CoreServices")
let count = mac ? 32 : 8  # the picture needs few, the memory many
# one grid of n x n vertices, two triangles a cell, loaded `count` times
let n = 181
let pos = String.pack("f32", range(n * n).flat_map(|v| [to_float(v / n), 0.0, to_float(v % n)]).collect())
let idx = String.pack("u16", range((n - 1) * (n - 1)).flat_map(fn (c) {
  let a = (c / (n - 1)) * n + c % (n - 1)
  [a, a + 1, a + n, a + 1, a + n + 1, a + n]
}).collect())
let grids = iota(count).map(fn (k) {
  let m = view.add_mesh().material(view.add_material().rgb(7 * k, 255 - 7 * k, 128).unlit())
  m.load(pos, idx)
  # each grid over most of the one below it and a step along, so an edge of
  # each shows; the top one is drawn first, so the depth written before a
  # split hides what is drawn after it
  m.move(4.0 * k, 2.0 * k, -4.0 * k).order(count - k)
})
fn shot(name) {
  for _ in 0..(mac ? 3 : 1) {
    view.render_to(target, 90.0, 140.0, 330.0, 140.0, 0.0, 40.0, 0.0, 1.0, 0.0, 60.0)
    view.begin_2d()
    view.present()
  }
  view.begin_2d()
  view.sprite(target, 0.0, 0.0, 64.0, 48.0)
  view.screenshot(name)
  view.present()
  Sys.memory_footprint()
}
view.pass_triangles(70_000)
for g in grids[1..] { g.hide() }
let one = shot("one.png")
for g in grids[1..] { g.show() }
let split = shot("split.png")
view.pass_triangles(0)
shot("whole.png")
println("split or not, the same picture: {FS.read("split.png") == FS.read("whole.png")}")
println("a split pass holds little on the Mac: {!mac || split - one < 100 * 1_048_576}")
try {
  view.pass_triangles(-1)
} catch e {
  println("{e.kind}: {e.message}")
}
view.drop()
EOS

# Run one program on both engines: it must exit 0 and the engines must print the
# same lines, each of which must include every expected line given after the name.
run_pair() {
  local name="$1"; shift
  for engine in "--vm" "--jit"; do
    if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" "scene_$name.cul" > "$name${engine}.txt" 2> "$name${engine}.err"; then
      echo "${prefix}scene_api_test: $name program $engine exited non-zero:" >&2
      cat "$name${engine}.txt" "$name${engine}.err" >&2
      exit 1
    fi
  done
  if ! diff -q "$name--vm.txt" "$name--jit.txt" > /dev/null; then
    echo "${prefix}scene_api_test: the VM and the JIT disagree on $name:" >&2
    cat "$name--vm.txt" "$name--jit.txt" >&2
    exit 1
  fi
  for want in "$@"; do
    if ! grep -qxF "$want" "$name--vm.txt"; then
      echo "${prefix}scene_api_test: $name line missing: $want" >&2
      cat "$name--vm.txt" >&2
      exit 1
    fi
  done
}

run_pair nosun "unlit pixels not magenta: 0"
echo "OK: with no sun() call an unlit surface keeps its colour"
run_pair pmip "near stays sharp: true" "far is averaged: true" \
  "majority keeps near texels pure and averages far: true" \
  "coverage greys only the edges: true" "unknown name keeps the last filter: true" \
  "anisotropy keeps slanted stripes: true" "anisotropy 1 reads as before: true" \
  "majority reads a slanted footprint along it: true" \
  "ValueError: tex.anisotropy: n must be 1 to 16, got 0" \
  "ValueError: tex.anisotropy: n must be 1 to 16, got 17"
echo "OK: point_mipmap keeps near texels sharp and averages far ones; point_coverage greys only their edges"
run_pair pmaj "majority rounds the texel: true"
run_pair dmaj "a detail texture's majority keeps near texels pure and averages far: true"
run_pair rsky "steeply down keeps the colour, grazing takes the sky: true" "masked, the alpha 0 half reflects none: true" \
  "strength 0 reflects none: true" "strength 0 masks nothing: true" "f0 past 1: ValueError" "outside under 0: ValueError" "the alpha 0 half takes the outside strength: true" \
  "the sun ahead glints in its colour, no brighter: true" "behind the eye or under the plane it does not: true" \
  "masked, the alpha 0 half has no sun: true" "a sun or a ripple under 0, or no waves: ValueError ValueError ValueError" \
  "the ripple breaks the path where the detail is dark: true"
run_pair sunsh "the box's shade keeps the floor, the sun's side its colour: true" \
  "kept while nothing changes: true" "the shadow follows its box: true" \
  "a box twice in one place is kept too: true" "deep darkens the shade alone: true" \
  "the shade fades out before the reach's end: true true" "a surface's own shade is deep within it alone: true true" \
  "a mesh built anew takes its shadow along: true" \
  "a surface that casts none has none: true" "reach 0 is off: true" \
  "no sun mirrored in the shadow: true" "a reach under 0, no texels: ValueError ValueError" \
  "a shadow's edge does not step with its maps' texels: true" \
  "no floor, lo not under hi, deep past 1: ValueError ValueError ValueError"
echo "OK: the sun's shadows fall on baked colours, their maps kept while nothing in them changes"
run_pair shade "a flat face takes one light: true" "smoothed, its normals': true" \
  "past lo and hi the two lights alone: true" "turned with its node, seen from behind: true" \
  "smoothed, the sky follows the normals: true" \
  "no way, lo not under hi, a light under 0: ValueError ValueError ValueError"
echo "OK: mat.shade lights an unlit surface by its plane or, smoothed, its normals"
run_pair cutrt "a kept cutout is opaque in a target: true"
run_pair edge "the ball is drawn whole: true" \
  "faced squarely it is whole, toward its outline it thins: true" "equal is off: true" \
  "inset, its edge stands where the alpha says: true" "inset by 0, at its outline: true" \
  "k 0 is off: true" "backlit, the outline takes the rim, the middle not: true" \
  "the alpha is the facing, not coverage: true" "any alpha above 0 covers: true" \
  "inset, its edge runs between the texels: true" \
  "gone past whole: ValueError" "whole past 1: ValueError" "alpha and inset: ValueError" \
  "with a masked detail: ValueError ValueError" "with a masked reflect_sky: ValueError ValueError" \
  "a rim with no way, or k under 0: ValueError ValueError" \
  "a surface keeps none of the one drawn before's: true"
echo "OK: edge_fade thins a surface toward its outline, rim lights it against the light"
echo "OK: a cutout drawn into a render target covers its pixels whole"
echo "OK: point_majority draws a lone magnified texel round, not square"
run_pair tmips "size 64.0x64.0" "near is level 0: true" "far is a given level: true" \
  "mip_bias reads coarser levels: true true false" \
  "ValueError: view.texture_mips: levels is empty" \
  "ValueError: view.texture_mips: a 64x64 texture has 7 levels down to 1x1, got 3" \
  "ValueError: view.texture_mips: a 64x64 texture has 7 levels down to 1x1, got 2" \
  "ValueError: view.texture_mips: levels[2] is 8x8, expected 16x16" \
  "TypeError: view.texture_mips: levels must be an Array of Scene.Image" \
  "TypeError: view.texture_mips: levels[1] is Long, not a Scene.Image" "rect 4.0x2.0"
echo "OK: texture_mips samples the levels it is given, mip_bias levels coarser"
run_pair mload "vertices 4" "bound 5.1962, pushed 5.1962" "same frame: true" "drawn: true" "left out reads up and zero: true" \
  "i16 positions: same frame true, vertices 4, bound 332.6" "i16 with them left out: true" \
  "a refused i16 load keeps its vertices: 4, drawing nothing: true" \
  "built from them: 10 vertices, bound 332.6" \
  "ValueError: node.load: positions is 11 bytes, expected 8 per vertex (4 x i16)" \
  "ValueError: node.load: positions_as is 'u16', expected 'f32' or 'i16'" \
  "index past the vertices draws nothing: true" "pushed after a refused load: 10" \
  "ValueError: node.load: positions is 11 bytes, expected 12 per vertex (3 x f32)" \
  "ValueError: node.load: indices is 5 bytes, expected 6 per triangle (3 x u16)" \
  "ValueError: node.load: normals is 11 bytes, expected 12 per vertex (3 x f32)" \
  "ValueError: node.load: uvs is 48 bytes, expected 8 per vertex (2 x f32)" \
  "ValueError: node.load: colours is 48 bytes, expected 4 per vertex (rgba u8)" \
  "a million vertices load fast: true" \
  "recoloured: true, vertices 4" "colours onto a mesh without: true" "recoloured i16: true" \
  "ValueError: node.load_colours: colours is 3 bytes, expected 16 (rgba u8 for 4 vertices)" \
  "nothing uploaded: ValueError: node.load_colours: the node has no uploaded mesh" \
  "a box: ValueError: node.load_colours: the node has no uploaded mesh" \
  "built lines: ValueError: node.load_colours: the node has no uploaded mesh" \
  "a dropped view's mesh: ValueError: node.load_colours: the node has no uploaded mesh"
echo "OK: node.load draws what vertex_uv pushes, load_colours recolours it, and bad bytes are refused"
run_pair hfog "clear without fog: true" "down stays clear: true level hazes: true" \
  "bad arguments keep the fog: true" "falloff 0 is uniform: true" "fog() takes over: true"
echo "OK: height_fog clears a view from above and hazes a far level one"
blend_want=()
for state in "coverage 0" "coverage half" "coverage 1" "fogged" "fogged, coverage half"; do
  for mode in over add multiply screen; do blend_want+=("$state, $mode: true"); done
done
run_pair blend "${blend_want[@]}" "a multiply line: true" "a fogged multiply line: true" \
  "a multiply line's edges: part way true, one share true" \
  "brighter than 1, over: true"
echo "OK: a blend meets what is behind it by its coverage, and fog carries it to that blend's identity"
run_pair vcolor "uncoloured stays white: true" "corners take their colour: true" \
  "centre is the blend: true" "lit, white then blue: true"
echo "OK: vertex colours blend across a face, and an uncoloured mesh stays white"
run_pair tss "a 4x target is 16.0x16.0 to its readers: true" "1x is the default: true" \
  "1x edge is white or black: true" "2x and 4x average the edge pixel: true" \
  "the window's 2x averages the edge pixel without the post pass: true" \
  "solid inside, empty outside: true" "level 2 at 1x, 2x and 4x: true" \
  "ValueError: view.render_target: supersample must be 1 to 4, got 0" \
  "ValueError: view.render_target: supersample must be 1 to 4, got 5" \
  "ValueError: view.render_target: line_scale must be a positive number, got 0" \
  "ValueError: view.render_target: 65536x65536 is too large"
echo "OK: a supersampled render target averages its edges and keeps the output's mip levels"
run_pair shift "no shift is the middle, 0 none: true true" "shifted, the part right and up: true" \
  "the window's camera shifts alike, and is back: true true" \
  "a shadow falls, as crisp aside: true true"
echo "OK: a shifted lens shows what lies beside the picture, lines, billboards and all"
run_pair bias "biased: the marking only: true" "unbiased: the ground shows through: true"
echo "OK: depth_bias keeps a coplanar marking in front, near, far and grazing"
run_pair far "far from the origin: the wall in front only: true" "without it, the one behind: true"
echo "OK: a mesh far from its node's origin keeps its depth to centimetres"
run_pair fade "1x: each pixel wholly one of the pair, both in the band: true" \
  "near, the first; far, the second: true" \
  "4x: the far one's share is the distance's place in the band: true" \
  "equal distances turn it off: true"
echo "OK: distance_fade dithers a pair of coplanar levels across a band, each pixel once"
run_pair cover "1x: each pixel wholly kept or not, some of each: true" \
  "4x: half the alpha is half grey: true" \
  "4x: one over another covers more than one, less than all: true" \
  "4x: the grey is the alpha, all to none: true" \
  "4x: an alpha of 8 is that share within one triangle: true" \
  "off, the alpha is not read: true"
echo "OK: alpha_to_coverage keeps the share of a surface's pixels its vertex alpha says"
run_pair programs "the ball is drawn: true" \
  "lit: a cutout and a fade that drop nothing leave the picture: true" \
  "unlit: a cutout and a fade that drop nothing leave the picture: true" \
  "the light reaches the lit one only: true"
if grep -q "unloadable" programs--vm.err programs--jit.err; then
  echo "${prefix}scene_api_test: the GL driver complains of a sampler:" >&2
  cat programs--vm.err programs--jit.err >&2
  exit 1
fi
echo "OK: a surface's picture is the same whichever of the shader's programs draws it"
run_pair lines "4x: one pixel's worth a column, at every offset: true" \
  "1x: no column is empty: true" "diagonal unbroken: true steady: true" "width 3: true" \
  "line_scale 2: true" "world widths: near true far true thin true" \
  "world dots: a quarter true bounded true deep true" \
  "half a pixel is half as bright: true" \
  "material times segment colour: true" "hidden behind a box: true" \
  "depth_test(false) shows through: true" "just over the ground, at a grazing angle: true" \
  "a marking on a biased runway shows whole: true" \
  "a light on the runway's edge is not lost at the seam: true" \
  "a segment past the eye draws the part in front: true" \
  "a zero-length segment is a dot: true" \
  "dots far from the centre of a wide target: true" \
  "a segment seen end on: a whole dot true, hidden behind a wall true" \
  "facing: toward the eye true, away true, turned with the node true, both sides again true" \
  "facing: before the first true, after it true, a node with none true, through a stretch true" \
  "segments: as one by one true, the facing last set true, the colour last set true, 8 vertices" \
  "ValueError: lines.segments: ends is 3 bytes, expected 24 per segment (6 x f32)" \
  "ValueError: lines.segments: colours is 3 bytes, expected 4 per segment (rgba u8)" \
  "ValueError: lines.segments: facings is 3 bytes, expected 12 per segment (3 x f32)" \
  "ValueError: lines.facing: a direction of finite numbers, got (0, inf, 0)" \
  "refused adds none: 0" \
  "an edge coming down hides a light by parts: true" "fog reaches a line: true" \
  "distance_fade on a line: fading in true, fading out true, equal true" \
  "dots by their own distance: the far one fading in true, the near one fading out true" \
  "a surface between two lines: the box hides it true, it hides the line after it true, both lines past it true" \
  "a line's depth is its target's own: true" \
  "render_3d: about one window pixel a column: true" "ends 4 then 4" "a mesh takes no segment: 0" \
  "ValueError: add_lines: width must be a positive number of pixels, got 0" \
  "ValueError: add_lines: width must be a positive number of pixels, got -1" \
  "ValueError: add_lines: width must be a positive number of world units, got 0" \
  "ValueError: add_lines: widest must be a number of pixels, 0 or more, got -1" \
  "ValueError: add_lines: widest bounds a width in world units (world: true)"
echo "OK: 3D lines keep their width in output pixels, steady and unbroken in a 4x target"
run_pair detail "8 repeats on the water: true" "the land keeps its colour: true" \
  "the water's mean is the texture's: true" "uv() moves the texture, not the detail: true" \
  "far, the mean is unchanged: true" "masked, alpha is no longer coverage, cutout or not: true" \
  "without a detail texture, alpha is coverage: true" "nil removes it: true" "lit too: true"
echo "OK: a detail texture repeats at its own scale where the texture's alpha lets it"
run_pair life "a sprite outlives its handle: true" "text outlives its font: true"
echo "OK: a handle dropped before present() still draws what it was given"
run_pair textw "size 8: the ink spans text_width: true" "size 8: text_height is the drawn size: true" \
  "size 10: the ink spans text_width: true" "size 10: text_height is the drawn size: true" \
  "size 15: the ink spans text_width: true" "size 15: text_height is the drawn size: true" \
  "size 20: the ink spans text_width: true" "size 20: text_height is the drawn size: true" \
  "size 25: the ink spans text_width: true" "size 25: text_height is the drawn size: true"
echo "OK: the built-in font's text_width and text_height are the box DrawText's rule draws"
run_pair passes "split or not, the same picture: true" "a split pass holds little on the Mac: true" \
  "ValueError: view.pass_triangles: n must be 0 (no limit) or more, got -1"
echo "OK: a lit pass split by pass_triangles draws the same picture in little of the tiler's memory"

for engine in "--vm" "--jit"; do
  if ! CULEBRA_CANVAS_HEADLESS=1 "$CULEBRA" "$engine" scene_api.cul "$TTF" > "out${engine}.txt" 2> "out${engine}.err"; then
    echo "${prefix}scene_api_test: $engine exited non-zero:" >&2
    cat "out${engine}.txt" "out${engine}.err" >&2
    fail=1
  fi
done
[ $fail -eq 0 ] || exit 1

if ! diff "out--vm.txt" "out--jit.txt" > diff.txt; then
  echo "${prefix}scene_api_test: the VM and the JIT disagree:" >&2
  cat diff.txt >&2
  exit 1
fi

# The answers that are fixed by construction, whichever engine ran them.
expect() {
  if ! grep -qxF "$1" "out--vm.txt"; then
    echo "${prefix}scene_api_test: expected line missing: $1" >&2
    cat "out--vm.txt" >&2
    fail=1
  fi
}
expect "checker 64.0x64.0 grain 32.0 canvas 32.0x32.0"
expect "sizes: ValueError: view.checker: 65536x65536 is too large | ValueError: view.grain: 65536x65536 is too large | ValueError: view.render_target: 65536x65536 is too large | ValueError: view.canvas: width and height must not be negative, got -1x8"
expect "ball 3.0 0.5 0.0"
expect "keys false false false false false"
expect "typed '' '' '' ''"
expect "joy 0.0 false 0 0 true '' ''"
expect "closing false -> true"
expect "screenshot true"
expect "screen scale>0 true room true"
expect "gpu true"
expect "window 320.0x240.0 density>=1 true fps>=0 true time>0 true resized true clipboard 'scene'"
expect "fullscreen-was true"
expect "mouse true dx true wheel 0.0 false false false"
expect "resized frame drew: true"
expect "font 24.0 glyphs 12 bytes-form 24.0 12"
expect "font metrics: baseline 19.0 em 19.835 ink 19 | at 48 38.0 39.671 | built-in 20 16.0 20.0 | built-in 5 8.0 10.0"
expect "font sizes: ValueError: view.font: 12 glyphs at size 100000 is too large | ValueError: view.font_bytes: 95 glyphs at size 1024 is too large"
expect "text_width grows true default true height true"
expect "image text too large: ValueError true true"
expect "image text with a font drew: true"
expect "graph 1 2.0 3.0 true false 0 3"
expect "bounds 0.0 0.1732 0.1 2.0 0.1732"
expect "find/child_at errors: RuntimeError RuntimeError"
expect "removed 0 false"
expect "root removed false"
expect "culling invisible: true"
expect "missing font: RuntimeError | no bytes: RuntimeError"
expect "2d frame drew: true"
expect "fills drawn: [true, true, true, true, true, true]"
expect "2D edges smoothed on the Mac: true"
expect "clip cut: true"
expect "texture(material): TypeError"
expect "material(texture): TypeError"
expect "texture(dropped): ClosedError"
expect "nested canvas: RuntimeError"
[ $fail -eq 0 ] || exit 1

echo "OK: every Scene method binds and the engines agree ($(wc -l < out--vm.txt | tr -d ' ') lines)"
