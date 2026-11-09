// SPDX-License-Identifier: Apache-2.0
//! The safety layer (the safe core's Slint overlay), rendered headless on this
//! machine with the renderer the safe core actually uses.
//!
//! Slint's software renderer, the same `Bgra8` premultiplied target pixel as
//! platform/fw/rust/src/lib.rs, and a fully transparent background -- so the
//! PNG this writes has alpha exactly where the safe core puts pixels on the
//! panel and nowhere else. That alpha channel is what tests/ui_layers checks
//! the rich UI against.
//!
//! It also prints the renderer's dirty rectangles as JSON on stdout, for two
//! renders: the first full one, and one tick later with values changed, into
//! the buffer it just drew. The second set is the one that matters -- on the
//! i.MX8MP the M7 keeps one overlay buffer and composites only those
//! rectangles into the A53's published frame
//! (platform/fw_imx8mp/src/display_m7.c), so a rectangle outside the panel, or
//! a readout that changed without one, is the failure the arrangement must not
//! have.
//!
//!   UICHECK_W / UICHECK_H  panel size
//!   UICHECK_ALIVE          1: a rich UI is running, so draw only the safety
//!                          elements; 0: draw the standalone fallback too
//!   UICHECK_SCENE          0: the meter cluster, 1: the medical monitor
//!   UICHECK_APP_DRAWS_FUEL 1 (default): the application draws the fuel gauge
//!                          (the i.MX8MP M7's setting); 0: the layer does (the
//!                          AM62P R5F's)
//!   UICHECK_OUT            where to write the RGBA PNG
use std::cell::RefCell;
use std::rc::Rc;

use slint::platform::software_renderer::{
    MinimalSoftwareWindow, PremultipliedRgbaColor, RepaintBufferType, TargetPixel,
};
use slint::platform::{Platform, WindowAdapter};
use slint::{ComponentHandle, PhysicalSize, PlatformError};

include!(env!("UICHECK_SAFETY_RS"));

/// The overlay pixel, byte for byte as the DSS and the LCDIF see it: B,G,R,A
/// with premultiplied alpha. Copied from platform/fw/rust/src/lib.rs on
/// purpose -- a host check that blended differently from the target would be
/// checking something else.
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Bgra8 {
    b: u8,
    g: u8,
    r: u8,
    a: u8,
}

impl TargetPixel for Bgra8 {
    fn blend(&mut self, color: PremultipliedRgbaColor) {
        let a = (u8::MAX - color.alpha) as u16;
        self.r = (self.r as u16 * a / 255) as u8 + color.red;
        self.g = (self.g as u16 * a / 255) as u8 + color.green;
        self.b = (self.b as u16 * a / 255) as u8 + color.blue;
        self.a = (self.a as u16 + color.alpha as u16 - (self.a as u16 * color.alpha as u16) / 255)
            as u8;
    }
    fn from_rgb(r: u8, g: u8, b: u8) -> Self {
        Self { b, g, r, a: 255 }
    }
    fn background() -> Self {
        Self { b: 0, g: 0, r: 0, a: 0 }
    }
}

struct Plat {
    window: Rc<MinimalSoftwareWindow>,
    start: std::time::Instant,
}
impl Platform for Plat {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        Ok(self.window.clone())
    }
    fn duration_since_start(&self) -> std::time::Duration {
        self.start.elapsed()
    }
}

thread_local! { static WINDOW: RefCell<Option<Rc<MinimalSoftwareWindow>>> = const { RefCell::new(None) }; }

fn env_u32(name: &str, default: u32) -> u32 {
    std::env::var(name).ok().and_then(|v| v.parse().ok()).unwrap_or(default)
}

fn main() {
    let w = env_u32("UICHECK_W", 1280);
    let h = env_u32("UICHECK_H", 800);
    let alive = env_u32("UICHECK_ALIVE", 1) != 0;
    let out_path = std::env::var("UICHECK_OUT").unwrap_or_else(|_| "safety.png".into());

    // NewBuffer: this buffer has never been drawn into, so the renderer must
    // not assume anything survives from a previous frame. It is also what makes
    // the reported region the WHOLE of what the layer occupies rather than just
    // what changed -- which is what the check needs.
    let window = MinimalSoftwareWindow::new(RepaintBufferType::NewBuffer);
    WINDOW.with(|s| *s.borrow_mut() = Some(window.clone()));
    slint::platform::set_platform(Box::new(Plat {
        window: window.clone(),
        start: std::time::Instant::now(),
    }))
    .unwrap();

    let ui = SafetyWindow::new().expect("component");
    // The same pose the rich renderer uses, so the two frames are of one moment.
    ui.set_speed_x10(1234);
    ui.set_speed_valid(true);
    ui.set_gear(3);
    ui.set_gear_valid(true);
    ui.set_fuel_ml(27500);
    ui.set_fuel_valid(true);
    ui.set_tank_ml(45000);
    ui.set_turn_left(true);
    ui.set_lights(true);
    ui.set_ready(true);
    ui.set_blink_fast(true);
    ui.set_alive(alive);
    // UICHECK_EVER: the full UI ran earlier this boot (FULL UI RESTARTING).
    ui.set_app_ever_alive(env_u32("UICHECK_EVER", alive as u32) != 0);
    ui.set_safety_frame(42);
    // As the i.MX8MP M7 sets them (platform/fw_imx8mp/src/display_m7.c):
    // the route-3 cluster draws a flat background and its own fuel gauge.
    ui.set_flat_background(true);
    ui.set_app_draws_fuel(env_u32("UICHECK_APP_DRAWS_FUEL", 1) != 0);
    // The medical monitor, in the pose rich.rs uses.
    let scene = env_u32("UICHECK_SCENE", 0) as i32;
    ui.set_scene(scene);
    ui.set_hr(72);
    ui.set_hr_valid(true);
    ui.set_spo2(91);
    ui.set_spo2_valid(true);
    ui.set_spo2_low(true);
    ui.set_resp(16);
    ui.set_resp_valid(true);
    ui.set_blink_slow(false);
    ui.window().set_size(PhysicalSize::new(w, h));
    ui.show().unwrap();

    let mut pixels = vec![Bgra8::default(); (w * h) as usize];

    // Pass 1: the whole layer, into a buffer that has never been drawn into.
    // Its pixels are the PNG -- everything the safe core puts on the panel.
    let full = render_once(&window, &mut pixels, w, RepaintBufferType::NewBuffer, true);
    assert!(!full.is_empty(), "the safety layer drew nothing");
    // The PNG is this frame. Pass 2 below draws into the same buffer, as the M7
    // does, and would otherwise leave the PNG holding two frames' values at once.
    let shown = pixels.clone();

    // Pass 2: one tick later, into the buffer it just drew -- which is exactly
    // what the M7 does (display_m7.c calls fw_display_slint_reused_buffer(true)
    // and composites only the rectangles this reports).
    //
    // ONE readout changes, the speed. Slint's DirtyRegion holds at most three
    // rectangles (MAX_COUNT in internal/core/partial_renderer.rs) and merges
    // beyond that, so changing the speed at the top and the fuel at the bottom
    // together comes back as one rectangle covering nearly the whole panel --
    // true, useless, and indistinguishable from a full repaint. With only the
    // speed moving, where the rectangle lands is a fact about the layout.
    // In the medical monitor the heart rate is that one readout.
    if scene == 1 {
        ui.set_hr(75);
    } else {
        ui.set_speed_x10(1310);
    }
    // No forced redraw here: the point is which rectangles the changed values
    // alone produce. Forcing one would report the whole window and prove nothing.
    let settling = render_once(&window, &mut pixels, w, RepaintBufferType::ReusedBuffer, false);
    // Pass 3: and again. Pass 2 still carries the full repaint of pass 1 in the
    // renderer's history -- with a reused buffer a frame's dirty region is the
    // union of this frame's changes and the last frame's, and the last frame
    // was everything. Pass 3 is the first one whose history is itself a partial
    // frame, so it is the steady state the M7 actually runs in.
    if scene == 1 {
        ui.set_hr(78);
    } else {
        ui.set_speed_x10(1287);
    }
    let incremental = render_once(&window, &mut pixels, w, RepaintBufferType::ReusedBuffer, false);
    eprintln!("settling pass: {} rectangles", settling.len());

    let mut rgba = Vec::with_capacity(shown.len() * 4);
    for p in &shown {
        rgba.extend_from_slice(&[p.r, p.g, p.b, p.a]);
    }
    let f = std::fs::File::create(&out_path).unwrap();
    let mut enc = png::Encoder::new(std::io::BufWriter::new(f), w, h);
    enc.set_color(png::ColorType::Rgba);
    enc.set_depth(png::BitDepth::Eight);
    enc.write_header().unwrap().write_image_data(&rgba).unwrap();
    eprintln!(
        "wrote {out_path} ({w}x{h}, alive={alive}); {} full rectangles, {} after one tick",
        full.len(),
        incremental.len()
    );

    println!(
        "{{\"w\": {w}, \"h\": {h}, \"full\": [{}], \"incremental\": [{}]}}",
        json_rects(&full),
        json_rects(&incremental)
    );
}

fn render_once(
    window: &Rc<MinimalSoftwareWindow>,
    pixels: &mut [Bgra8],
    stride: u32,
    buffer_type: RepaintBufferType,
    force_full: bool,
) -> Vec<[u32; 4]> {
    let mut rects = Vec::new();
    slint::platform::update_timers_and_animations();
    if force_full {
        window.request_redraw();
    }
    window.draw_if_needed(|renderer| {
        renderer.set_repaint_buffer_type(buffer_type);
        let region = renderer.render(pixels, stride as usize);
        for (pos, size) in region.iter() {
            rects.push([pos.x as u32, pos.y as u32, size.width, size.height]);
        }
    });
    rects
}

fn json_rects(rects: &[[u32; 4]]) -> String {
    rects
        .iter()
        .map(|r| format!("[{}, {}, {}, {}]", r[0], r[1], r[2], r[3]))
        .collect::<Vec<_>>()
        .join(", ")
}
