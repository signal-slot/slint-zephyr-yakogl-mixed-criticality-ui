// SPDX-License-Identifier: Apache-2.0
//! The safety layer of the meter cluster, rendered by Slint's software renderer
//! on the MCU R5F (Zephyr, no_std). platform/fw/src/display_slint.c owns the
//! heap, the DSS buffers and the timing; this crate owns the Slint window and
//! draws it, premultiplied ARGB8888 with transparent background, straight into
//! the overlay plane's back buffer.
#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use alloc::rc::Rc;
use core::alloc::{GlobalAlloc, Layout};
use core::cell::RefCell;
use core::ffi::{c_char, c_void};
use slint::platform::software_renderer::{
    MinimalSoftwareWindow, PremultipliedRgbaColor, RepaintBufferType, TargetPixel,
};
use slint::platform::{Platform, WindowAdapter};
use slint::PhysicalSize;

slint::include_modules!();

// The composition engine's C functions (ce_*) are exported from this
// staticlib; nothing in Rust calls them, so the crate is named to be linked.
#[cfg(feature = "composition")]
extern crate composition_ffi;

// ---------------------------------------------------------------------------
// C runtime glue (platform/fw/src/display_slint.c)
// ---------------------------------------------------------------------------

extern "C" {
    fn safety_ui_alloc(alignment: usize, size: usize) -> *mut c_void;
    fn safety_ui_free(ptr: *mut c_void);
    fn safety_ui_log(msg: *const c_char, len: usize);
    /// Monotonic milliseconds since boot (k_uptime_get): drives Slint's animations.
    fn safety_ui_now_ms() -> u64;
}

struct FwAlloc;

unsafe impl GlobalAlloc for FwAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let align = layout.align().max(core::mem::size_of::<usize>());
        safety_ui_alloc(align, layout.size().max(1)) as *mut u8
    }

    unsafe fn dealloc(&self, ptr: *mut u8, _layout: Layout) {
        safety_ui_free(ptr as *mut c_void);
    }
}

#[global_allocator]
static GLOBAL: FwAlloc = FwAlloc;

/// A core::fmt sink for the panic message: a fixed buffer handed to the C log.
struct LogBuf {
    buf: [u8; 160],
    n: usize,
}

impl core::fmt::Write for LogBuf {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &b in s.as_bytes() {
            if self.n < self.buf.len() {
                self.buf[self.n] = b;
                self.n += 1;
            }
        }
        Ok(())
    }
}

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    use core::fmt::Write;
    let mut lb = LogBuf { buf: [0; 160], n: 0 };
    let _ = write!(lb, "slint panic: {}", info);
    unsafe { safety_ui_log(lb.buf.as_ptr() as *const c_char, lb.n) };
    loop {}
}

// ---------------------------------------------------------------------------
// The DSS pixel: ARGB8888 little-endian = B,G,R,A bytes, premultiplied alpha
// (the plane is configured with PREMULT_ALPHA). Blends like Slint's own
// PremultipliedRgbaColor; the background is fully transparent so the
// application's frame shows through wherever the safety layer draws nothing.
// ---------------------------------------------------------------------------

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
        // An opaque source replaces the pixel and a transparent one leaves
        // it (premultiplied: its colour is 0 too), which is what the formula
        // below gives at those two ends. Most pixels are one or the other --
        // a window background is opaque over the whole screen -- and the
        // formula's read, four multiplies and divides cost the M7 about
        // 30-50 ms on a full repaint (2026-11-04 study).
        if color.alpha == u8::MAX {
            *self = Self { b: color.blue, g: color.green, r: color.red, a: u8::MAX };
            return;
        }
        if color.alpha == 0 {
            return;
        }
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

// ---------------------------------------------------------------------------
// Platform: one window, the software renderer, time from the kernel.
// Single-threaded by contract (Slint's `unsafe-single-threaded`): every entry
// point below runs on the firmware's main thread.
// ---------------------------------------------------------------------------

struct FwPlatform {
    window: RefCell<Option<Rc<MinimalSoftwareWindow>>>,
}

impl Platform for FwPlatform {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, slint::PlatformError> {
        // The two DSS buffers alternate: the renderer repaints the union of the
        // last two frames' dirty regions.
        let w = MinimalSoftwareWindow::new(RepaintBufferType::SwappedBuffers);
        *self.window.borrow_mut() = Some(w.clone());
        Ok(w)
    }

    fn duration_since_start(&self) -> core::time::Duration {
        core::time::Duration::from_millis(unsafe { safety_ui_now_ms() })
    }
}

/// How many dirty rectangles safety_ui_last_dirty() will hand back. Slint's
/// software renderer produces a handful for a UI like this one; a caller that
/// asks for fewer gets fewer, and one that runs out is told so.
const MAX_DIRTY_RECTS: usize = 16;

struct State {
    ui: Option<SafetyWindow>,
    window: Option<Rc<MinimalSoftwareWindow>>,
    width: u32,
    height: u32,
    /// Set when the caller draws into one buffer it keeps, rather than two it
    /// swaps: see safety_ui_set_reused_buffer().
    reused_buffer: bool,
    /// x, y, w, h of each rectangle the last render drew into.
    dirty: [[u32; 4]; MAX_DIRTY_RECTS],
    dirty_count: usize,
}

struct Single<T>(core::cell::UnsafeCell<T>);
unsafe impl<T> Sync for Single<T> {}
impl<T> Single<T> {
    /// Safety: single-threaded by contract (see above).
    unsafe fn get(&self) -> &mut T {
        &mut *self.0.get()
    }
}

static STATE: Single<State> = Single(core::cell::UnsafeCell::new(State {
    ui: None,
    window: None,
    width: 0,
    height: 0,
    reused_buffer: false,
    dirty: [[0; 4]; MAX_DIRTY_RECTS],
    dirty_count: 0,
}));

/// The inputs of the safety layer, filled from the platform model by
/// display_slint.c. Layout shared with `struct safety_ui_state` there.
#[repr(C)]
pub struct SafetyUiState {
    pub speed_x10: i32,
    pub gear: i32,
    pub fuel_ml: i32,
    pub tank_ml: i32,
    pub safety_frame: i32,
    pub speed_valid: u8,
    pub gear_valid: u8,
    pub fuel_valid: u8,
    pub turn_left: u8,
    pub turn_right: u8,
    pub lights: u8,
    pub ready: u8,
    pub engine_warn: u8,
    pub fuel_low: u8,
    pub fuel_empty: u8,
    pub blink_fast: u8,
    pub blink_slow: u8,
    pub alive: u8,
    pub app_ever_alive: u8,
    /* medical monitor */
    pub scene: u8,
    pub hr_valid: u8,
    pub spo2_valid: u8,
    pub resp_valid: u8,
    pub lead_off: u8,
    pub signal_invalid: u8,
    pub hr_limit: u8,
    pub spo2_low: u8,
    pub hr: i32,
    pub spo2: i32,
    pub resp: i32,
}

/// Create the platform, the window and the component. Returns 0, or 1 when
/// the platform was already set, 2 when the component failed to build.
#[no_mangle]
pub extern "C" fn safety_ui_init(width: u32, height: u32) -> i32 {
    let state = unsafe { STATE.get() };
    if state.ui.is_some() {
        return 0;
    }
    let platform = Box::new(FwPlatform { window: RefCell::new(None) });
    let window_cell = &platform.window as *const RefCell<Option<Rc<MinimalSoftwareWindow>>>;
    if slint::platform::set_platform(platform).is_err() {
        return 1;
    }
    let Ok(ui) = SafetyWindow::new() else { return 2 };
    // Safety: the platform lives for the rest of the boot (set_platform leaks it).
    let window = unsafe { (*window_cell).borrow().clone() };
    let Some(window) = window else { return 2 };
    window.set_size(PhysicalSize::new(width, height));
    if ui.show().is_err() {
        return 3;
    }
    state.width = width;
    state.height = height;
    state.window = Some(window);
    state.ui = Some(ui);
    0
}

/// Push the platform model into the UI. A no-op before safety_ui_init().
///
/// # Safety
/// `s` must point to a valid `SafetyUiState`.
#[no_mangle]
pub unsafe extern "C" fn safety_ui_set(s: *const SafetyUiState) -> i32 {
    let state = unsafe { STATE.get() };
    let Some(ui) = state.ui.as_ref() else { return 1 };
    let s = unsafe { &*s };
    ui.set_speed_x10(s.speed_x10);
    ui.set_speed_valid(s.speed_valid != 0);
    ui.set_gear(s.gear);
    ui.set_gear_valid(s.gear_valid != 0);
    ui.set_fuel_ml(s.fuel_ml);
    ui.set_fuel_valid(s.fuel_valid != 0);
    ui.set_tank_ml(s.tank_ml);
    ui.set_turn_left(s.turn_left != 0);
    ui.set_turn_right(s.turn_right != 0);
    ui.set_lights(s.lights != 0);
    ui.set_ready(s.ready != 0);
    ui.set_engine_warn(s.engine_warn != 0);
    ui.set_fuel_low(s.fuel_low != 0);
    ui.set_fuel_empty(s.fuel_empty != 0);
    ui.set_blink_fast(s.blink_fast != 0);
    ui.set_blink_slow(s.blink_slow != 0);
    ui.set_alive(s.alive != 0);
    ui.set_app_ever_alive(s.app_ever_alive != 0);
    ui.set_safety_frame(s.safety_frame);
    ui.set_scene(s.scene as i32);
    ui.set_hr(s.hr);
    ui.set_hr_valid(s.hr_valid != 0);
    ui.set_spo2(s.spo2);
    ui.set_spo2_valid(s.spo2_valid != 0);
    ui.set_resp(s.resp);
    ui.set_resp_valid(s.resp_valid != 0);
    ui.set_lead_off(s.lead_off != 0);
    ui.set_signal_invalid(s.signal_invalid != 0);
    ui.set_hr_limit(s.hr_limit != 0);
    ui.set_spo2_low(s.spo2_low != 0);
    0
}

/// Draw the window into `buf` (ARGB8888, `stride_px` pixels per row, the
/// window's size) if anything changed. `full` repaints everything (the buffer
/// content is unknown: a state transition reaching both DSS buffers).
/// Returns 1 when the buffer was drawn into, 0 when nothing changed, -1 before
/// safety_ui_init().
///
/// # Safety
/// `buf` must hold `stride_px * height` pixels and stay unused by the DSS
/// (the back buffer) for the duration of the call.
#[no_mangle]
pub unsafe extern "C" fn safety_ui_render(buf: *mut u32, stride_px: u32, full: i32) -> i32 {
    let state = unsafe { STATE.get() };
    let (Some(window), Some(_ui)) = (state.window.as_ref(), state.ui.as_ref()) else {
        return -1;
    };
    slint::platform::update_timers_and_animations();
    let pixels: &mut [Bgra8] = unsafe {
        core::slice::from_raw_parts_mut(buf as *mut Bgra8, stride_px as usize * state.height as usize)
    };
    // The buffer the caller keeps between frames decides how much of the
    // dirty-region history still applies to it.
    let steady = if state.reused_buffer {
        RepaintBufferType::ReusedBuffer
    } else {
        RepaintBufferType::SwappedBuffers
    };
    state.dirty_count = 0;
    if full != 0 {
        // This buffer's content is unknown: the whole window is dirty
        // (refresh-phase in ui/safety.slint), with the item cache kept.
        if let Some(ui) = state.ui.as_ref() {
            ui.set_refresh_phase(!ui.get_refresh_phase());
        }
        WindowAdapter::request_redraw(&**window);
    }
    let drawn = window.draw_if_needed(|renderer| {
        // A no-op unless `steady` changed, which clears the item cache (the
        // render is then whole anyway).
        renderer.set_repaint_buffer_type(steady);
        let region = renderer.render(pixels, stride_px as usize);
        for (pos, size) in region.iter() {
            if state.dirty_count == MAX_DIRTY_RECTS {
                // More rectangles than we can hand over: fall back to the one
                // rectangle that certainly covers them all.
                let origin = region.bounding_box_origin();
                let bb = region.bounding_box_size();
                state.dirty[0] = [origin.x as u32, origin.y as u32, bb.width, bb.height];
                state.dirty_count = 1;
                break;
            }
            state.dirty[state.dirty_count] =
                [pos.x as u32, pos.y as u32, size.width, size.height];
            state.dirty_count += 1;
        }
    });
    drawn as i32
}

/// Draw the cluster's background picture -- the window background and nothing
/// else (`background-only` in ui/safety.slint) -- into `buf`, the whole window,
/// `stride_px` pixels per row. Opaque, so every pixel comes out with alpha 255:
/// ARGB8888 here is XRGB8888 to the display.
///
/// For a firmware that renders the background ONCE into a buffer of its own
/// (the i.MX8MP M7, for the A53 to draw under its UI). It leaves the layer as it
/// found it: the property is cleared again and the next safety_ui_render()
/// must be a full one, which the M7's first frame is anyway. Returns 1 when it
/// drew, 0 when Slint had nothing to draw, -1 before safety_ui_init().
///
/// # Safety
/// `buf` must hold `stride_px * height` pixels.
#[no_mangle]
pub unsafe extern "C" fn safety_ui_render_background(buf: *mut u32, stride_px: u32) -> i32 {
    let state = unsafe { STATE.get() };
    let (Some(window), Some(ui)) = (state.window.as_ref(), state.ui.as_ref()) else {
        return -1;
    };
    let pixels: &mut [Bgra8] = unsafe {
        core::slice::from_raw_parts_mut(buf as *mut Bgra8, stride_px as usize * state.height as usize)
    };
    ui.set_background_only(true);
    WindowAdapter::request_redraw(&**window);
    let drawn = window.draw_if_needed(|renderer| {
        // Every pixel: this buffer has never been drawn into.
        renderer.set_repaint_buffer_type(RepaintBufferType::NewBuffer);
        renderer.render(pixels, stride_px as usize);
    });
    ui.set_background_only(false);
    WindowAdapter::request_redraw(&**window);
    drawn as i32
}

/// Whether the application under the layer draws the fuel gauge itself
/// (safety.slint `app-draws-fuel`).
#[no_mangle]
pub extern "C" fn safety_ui_set_app_draws_fuel(on: i32) {
    let state = unsafe { STATE.get() };
    if let Some(ui) = state.ui.as_ref() {
        ui.set_app_draws_fuel(on != 0);
    }
}

/// Whether the background without an application is the flat bottom colour
/// (safety.slint `flat-background`) instead of the gradient.
#[no_mangle]
pub extern "C" fn safety_ui_set_flat_background(on: i32) {
    let state = unsafe { STATE.get() };
    if let Some(ui) = state.ui.as_ref() {
        ui.set_flat_background(on != 0);
    }
}

/// Say whether the caller draws into one buffer it keeps between frames
/// (`on` != 0) or two it swaps (the default).
///
/// It changes how much of the dirty-region history Slint may rely on. With two
/// buffers a frame's dirty region has to include the previous frame's, because
/// that is what the buffer now being drawn last held; with one, it must not,
/// because the buffer already holds the previous frame. Telling Slint the
/// truth is both cheaper and more correct: a caller with one buffer that
/// claims two repaints more than it needs, and one with two buffers that
/// claims one leaves stale pixels behind.
#[no_mangle]
pub extern "C" fn safety_ui_set_reused_buffer(on: i32) {
    let state = unsafe { STATE.get() };
    state.reused_buffer = on != 0;
}

/// The rectangles the last safety_ui_render() drew into, as x, y, w, h in
/// window coordinates, written into `out` (4 words each, at most `max`
/// rectangles). Returns how many were written, or -1 before init.
///
/// A caller that composites the safety layer over something else only has to
/// look at these; the rest of the window is exactly as it left it. When the
/// render produced more rectangles than `max`, or more than this crate keeps,
/// one rectangle covering all of them is returned instead -- always a superset,
/// never less than was drawn.
///
/// # Safety
/// `out` must have room for `max * 4` words.
#[no_mangle]
pub unsafe extern "C" fn safety_ui_last_dirty(out: *mut u32, max: u32) -> i32 {
    let state = unsafe { STATE.get() };
    if state.ui.is_none() {
        return -1;
    }
    if max == 0 {
        return 0;
    }
    let out = unsafe { core::slice::from_raw_parts_mut(out, max as usize * 4) };

    if state.dirty_count > max as usize {
        // Too many for this caller: give it the bounding box of the lot.
        let mut bb = state.dirty[0];
        for r in &state.dirty[1..state.dirty_count] {
            let x0 = bb[0].min(r[0]);
            let y0 = bb[1].min(r[1]);
            let x1 = (bb[0] + bb[2]).max(r[0] + r[2]);
            let y1 = (bb[1] + bb[3]).max(r[1] + r[3]);
            bb = [x0, y0, x1 - x0, y1 - y0];
        }
        out[..4].copy_from_slice(&bb);
        return 1;
    }
    for (i, r) in state.dirty[..state.dirty_count].iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(r);
    }
    state.dirty_count as i32
}
