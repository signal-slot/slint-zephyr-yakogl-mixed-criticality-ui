// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Signal Slot, Inc.
//! The Supervisor's rich UI: the meter cluster and the medical monitor
//! (../ui/cluster.slint, ../ui/medmon.slint) through Slint's FemtoVG OpenGL ES
//! 2.0 renderer on YakoGL, as a staticlib for supervisor/core/rich_ui.c. The C
//! API is ../include/rich_ui_slint.h.
//!
//! The platform glue -- the global allocator over the caller's heap, the
//! printk sink and panic handler, the `OpenGLInterface` over the caller's
//! get-proc hook, the window adapter and platform, and the route-3 window
//! clear -- is copied from yakogl's Slint sample
//! (https://github.com/signal-slot/yakogl, examples/slint/rust/src/lib.rs
//! as of 2026-11-06, Apache-2.0): yakogl has it only inside that example crate,
//! not as a crate another program could depend on. The entry points and the
//! scene/patient/waveform setters are this repository's.
//!
//! Both designs are drawn with `standalone` off: the safety core draws its
//! elements over this picture (the platform's layering), so they are never
//! drawn here.
#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use alloc::rc::{Rc, Weak};
use core::alloc::{GlobalAlloc, Layout};
use core::cell::UnsafeCell;
use core::ffi::{c_char, c_void, CStr};
use core::fmt::Write;
use core::num::NonZeroU32;

use slint::platform::{Platform, Renderer, WindowAdapter};
use slint::{ComponentHandle, PhysicalSize, PlatformError, Window};

use i_slint_renderer_femtovg::opengl::OpenGLInterface;
use i_slint_renderer_femtovg::FemtoVGOpenGLRenderer;

slint::include_modules!();

// ---------------------------------------------------------------------------
// Zephyr runtime glue (yakogl examples/slint/rust/src/lib.rs)
// ---------------------------------------------------------------------------

extern "C" {
    /// The UI heap, a sys_heap over a static arena in rich_ui.c.
    fn slint_heap_alloc(alignment: usize, size: usize) -> *mut c_void;
    fn slint_heap_free(ptr: *mut c_void);
    fn printk(fmt: *const c_char, ...);
}

struct ZephyrAlloc;

unsafe impl GlobalAlloc for ZephyrAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let align = layout.align().max(core::mem::size_of::<usize>());
        // SAFETY: rich_ui.c's sys_heap wrapper; any size and power-of-two alignment.
        unsafe { slint_heap_alloc(align, layout.size().max(1)) as *mut u8 }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, _layout: Layout) {
        // SAFETY: `ptr` came from `alloc` above.
        unsafe { slint_heap_free(ptr as *mut c_void) }
    }
}

#[global_allocator]
static GLOBAL: ZephyrAlloc = ZephyrAlloc;

/// A `core::fmt` sink that prints through printk, a line at a time (the
/// buffer flushes on a newline or when full).
struct Pk {
    buf: [u8; 192],
    n: usize,
}

impl Pk {
    const fn new() -> Self {
        Pk { buf: [0; 192], n: 0 }
    }

    fn flush(&mut self) {
        if self.n > 0 {
            self.buf[self.n] = 0;
            // SAFETY: a NUL-terminated buffer through "%s".
            unsafe { printk(c"%s\n".as_ptr(), self.buf.as_ptr() as *const c_char) };
            self.n = 0;
        }
    }
}

impl Write for Pk {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &b in s.as_bytes() {
            if b == b'\n' || self.n >= self.buf.len() - 1 {
                self.flush();
                if b == b'\n' {
                    continue;
                }
            }
            self.buf[self.n] = b;
            self.n += 1;
        }
        Ok(())
    }
}

/// One console line.
macro_rules! line {
    ($($arg:tt)*) => {{
        let mut pk = Pk::new();
        let _ = write!(pk, $($arg)*);
        pk.flush();
    }};
}

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    // panic = "abort": print and spin; the Supervisor's watchdog resets the SoC.
    let mut w = Pk::new();
    let _ = w.write_str("rich_ui: rust panic: ");
    if let Some(loc) = info.location() {
        let _ = write!(w, "{}:{}:{}: ", loc.file(), loc.line(), loc.column());
    }
    let _ = write!(w, "{}", info.message());
    w.flush();
    loop {
        core::hint::spin_loop();
    }
}

// ---------------------------------------------------------------------------
// Single-threaded state (Slint's `unsafe-single-threaded` contract: rich_ui.c
// calls every entry point from its rich UI thread only).
// ---------------------------------------------------------------------------

type GetProc = extern "C" fn(*const c_char) -> *const c_void;

struct Single<T>(UnsafeCell<T>);
// SAFETY: only ever accessed from the one UI thread (see above).
unsafe impl<T> Sync for Single<T> {}
impl<T> Single<T> {
    const fn new(v: T) -> Self {
        Single(UnsafeCell::new(v))
    }
    /// # Safety
    /// The single UI thread only.
    #[allow(clippy::mut_from_ref)]
    unsafe fn get(&self) -> &mut T {
        // SAFETY: the caller's contract.
        unsafe { &mut *self.0.get() }
    }
}

struct State {
    get_proc: Option<GetProc>,
    adapter: Option<Rc<AppWindowAdapter>>,
    ui: Option<MainWindow>,
    platform_set: bool,
    /// Slint's clock (Platform::duration_since_start), set by each render.
    clock_ms: u64,
    /// Renders so far: the first few also clear the stencil (clear_window).
    renders: u32,
}

static STATE: Single<State> =
    Single::new(State { get_proc: None, adapter: None, ui: None, platform_set: false, clock_ms: 0, renders: 0 });

fn state() -> &'static mut State {
    // SAFETY: the single-threaded contract above.
    unsafe { STATE.get() }
}

type BoxErr = Box<dyn core::error::Error + Send + Sync>;

/// The caller's current GL ES 2.0 context; every entry point is looked up
/// through its get-proc hook.
struct GlContext;

#[allow(unsafe_code)]
unsafe impl OpenGLInterface for GlContext {
    fn ensure_current(&self) -> Result<(), BoxErr> {
        Ok(())
    }
    fn swap_buffers(&self) -> Result<(), BoxErr> {
        Ok(())
    }
    fn resize(&self, _width: NonZeroU32, _height: NonZeroU32) -> Result<(), BoxErr> {
        Ok(())
    }
    fn get_proc_address(&self, name: &CStr) -> *const c_void {
        match state().get_proc {
            Some(f) => f(name.as_ptr()),
            None => core::ptr::null(),
        }
    }
}

struct AppWindowAdapter {
    window: Window,
    renderer: FemtoVGOpenGLRenderer,
    size: PhysicalSize,
}

impl WindowAdapter for AppWindowAdapter {
    fn window(&self) -> &Window {
        &self.window
    }
    fn size(&self) -> PhysicalSize {
        self.size
    }
    fn renderer(&self) -> &dyn Renderer {
        &self.renderer
    }
}

struct AppPlatform {
    size: PhysicalSize,
}

impl Platform for AppPlatform {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        let renderer = FemtoVGOpenGLRenderer::new(GlContext)?;
        let size = self.size;
        let adapter = Rc::new_cyclic(|weak: &Weak<AppWindowAdapter>| AppWindowAdapter {
            window: Window::new(weak.clone()),
            renderer,
            size,
        });
        state().adapter = Some(adapter.clone());
        Ok(adapter)
    }

    fn duration_since_start(&self) -> core::time::Duration {
        core::time::Duration::from_millis(state().clock_ms)
    }
}

/// The platform and the component, made once; the window sized and shown.
/// 0, or 1 set_platform, 2 the component was not built, 3 show.
fn ensure_ui(get_proc: GetProc, width: u32, height: u32) -> i32 {
    let size = PhysicalSize::new(width, height);
    {
        let st = state();
        st.get_proc = Some(get_proc);
        if !st.platform_set {
            if slint::platform::set_platform(Box::new(AppPlatform { size })).is_err() {
                return 1;
            }
            st.platform_set = true;
        }
    }
    if state().ui.is_none() {
        match MainWindow::new() {
            Ok(ui) => {
                // the platform's layering: the safety core draws its own
                // elements over this picture
                ui.set_standalone(false);
                state().ui = Some(ui)
            }
            Err(_) => return 2,
        }
    }
    let Some(ui) = state().ui.as_ref() else {
        return 2;
    };
    ui.window().set_size(size);
    if ui.show().is_err() {
        return 3;
    }
    0
}

/// How many renders also clear the stencil: at least one per scan-out buffer
/// (rich_ui.c has four, each new to the renderer; its buffers are not taken
/// in a fixed order, so twice that).
const STENCIL_CLEARS: u32 = 8;

/// The window's clear, colour only, done here instead of by the renderer
/// (`set_skip_window_clear`), as yakogl's route-3 sample does it: FemtoVG's
/// clear_rect clears colour AND stencil every frame, and FemtoVG leaves the
/// stencil zero after every fill and stroke, so the stencil is cleared only
/// while its contents are unknown. The colour is the design's flat
/// background (`flat-background`: the cluster's bottom colour, black for the
/// monitor).
fn clear_window(get_proc: GetProc, with_stencil: bool) {
    type ClearColor = extern "C" fn(f32, f32, f32, f32);
    type Clear = extern "C" fn(u32);
    type Disable = extern "C" fn(u32);
    type StencilMask = extern "C" fn(u32);
    type ColorMask = extern "C" fn(u8, u8, u8, u8);
    const GL_COLOR_BUFFER_BIT: u32 = 0x4000;
    const GL_STENCIL_BUFFER_BIT: u32 = 0x0400;
    const GL_SCISSOR_TEST: u32 = 0x0C11;
    let Some(ui) = state().ui.as_ref() else {
        return;
    };
    let c = ui.get_flat_background();
    let f = |name: &CStr| get_proc(name.as_ptr());
    let (cc, cl, dis, sm, cm) =
        (f(c"glClearColor"), f(c"glClear"), f(c"glDisable"), f(c"glStencilMask"), f(c"glColorMask"));
    if cc.is_null() || cl.is_null() || dis.is_null() || sm.is_null() || cm.is_null() {
        return;
    }
    // SAFETY: the GL entry points of the current context, by their ES 2.0
    // signatures.
    unsafe {
        let (cc, cl, dis, sm, cm): (ClearColor, Clear, Disable, StencilMask, ColorMask) = (
            core::mem::transmute(cc),
            core::mem::transmute(cl),
            core::mem::transmute(dis),
            core::mem::transmute(sm),
            core::mem::transmute(cm),
        );
        dis(GL_SCISSOR_TEST);
        cm(1, 1, 1, 1);
        cc(c.red() as f32 / 255.0, c.green() as f32 / 255.0, c.blue() as f32 / 255.0, c.alpha() as f32 / 255.0);
        if with_stencil {
            sm(0xff);
            cl(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        } else {
            cl(GL_COLOR_BUFFER_BIT);
        }
    }
}

/// The return codes in words.
fn rc_what(rc: i32) -> &'static str {
    match rc {
        0 => "ok",
        1 => "set_platform failed",
        2 => "the component was not built",
        3 => "show failed",
        4 => "no window adapter",
        5 => "the renderer's render() failed",
        _ => "an unknown return code",
    }
}

// ---------------------------------------------------------------------------
// The vehicle: struct cluster_vehicle_state (cluster/frame_ring.h)
// ---------------------------------------------------------------------------

/// `struct cluster_vehicle_state`, 16 words.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct ClusterVehicle {
    pub gen: u32,
    pub time_ms: u32,
    pub speed_kmh_x10: i32,
    pub engine_rpm: i32,
    pub gear: i32,
    pub fuel_ml: i32,
    pub fuel_tank_ml: i32,
    pub odometer_m: i32,
    pub trip_m: i32,
    pub valid: u32,
    pub lamps: u32,
    pub warnings: u32,
    pub source: u32,
    pub reserved: [u32; 3],
}
const _: () = assert!(core::mem::size_of::<ClusterVehicle>() == 64);

// frame_ring.h CLUSTER_VEHICLE_VALID_*, CLUSTER_VEHICLE_LAMP_* / _ENGINE_RUNNING;
// abi.h CLUSTER_WARN_*.
const VALID_TRIP: u32 = 1 << 6;
const LAMP_TURN_LEFT: u32 = 1 << 0;
const LAMP_TURN_RIGHT: u32 = 1 << 1;
const LAMP_BLINK_ON: u32 = 1 << 2;
const LAMP_LOW_BEAM: u32 = 1 << 3;
const ENGINE_RUNNING: u32 = 1 << 4;
const WARN_FUEL_LOW: u32 = 1 << 0;
const WARN_FUEL_EMPTY: u32 = 1 << 1;
const WARN_ENGINE: u32 = 1 << 2;

/// The car at rest, before the safety core has published anything.
const AT_REST: ClusterVehicle = ClusterVehicle {
    gen: 0,
    time_ms: 0,
    speed_kmh_x10: 0,
    engine_rpm: 0,
    gear: 0,
    fuel_ml: 0,
    fuel_tank_ml: 45000,
    odometer_m: 0,
    trip_m: 0,
    valid: VALID_TRIP,
    lamps: 0,
    warnings: 0,
    source: 0,
    reserved: [0; 3],
};

fn set_vehicle(ui: &MainWindow, v: &ClusterVehicle, frame: u32) {
    let blink = v.lamps & LAMP_BLINK_ON != 0;
    ui.set_speed_x10(v.speed_kmh_x10);
    ui.set_rpm(v.engine_rpm);
    ui.set_fuel_ml(v.fuel_ml);
    ui.set_tank_ml(if v.fuel_tank_ml > 0 { v.fuel_tank_ml } else { 45000 });
    ui.set_trip_m(v.trip_m);
    ui.set_trip_valid(v.valid & VALID_TRIP != 0);
    ui.set_odo_m(v.odometer_m);
    ui.set_gear(v.gear);
    ui.set_engine_on(v.lamps & ENGINE_RUNNING != 0);
    ui.set_engine_warn(v.warnings & WARN_ENGINE != 0);
    ui.set_turn_left(blink && v.lamps & LAMP_TURN_LEFT != 0);
    ui.set_turn_right(blink && v.lamps & LAMP_TURN_RIGHT != 0);
    ui.set_lights(v.lamps & LAMP_LOW_BEAM != 0);
    ui.set_fuel_low(v.warnings & WARN_FUEL_LOW != 0);
    ui.set_fuel_empty(v.warnings & WARN_FUEL_EMPTY != 0);
    ui.set_uptime_secs((v.time_ms / 1000) as i32);
    ui.set_frame(frame as i32);
}

// ---------------------------------------------------------------------------
// The patient: struct rich_ui_patient (rich_ui_slint.h)
// ---------------------------------------------------------------------------

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct RichUiPatient {
    pub hr: i32,
    pub spo2: i32,
    pub resp: i32,
    pub lead_mask: i32,
    pub cursor_x: i32,
    pub flags: u32,
    pub time_ms: u32,
    pub frame: u32,
}
const _: () = assert!(core::mem::size_of::<RichUiPatient>() == 32);

const PT_HR_VALID: u32 = 1 << 0;
const PT_SPO2_VALID: u32 = 1 << 1;
const PT_RESP_VALID: u32 = 1 << 2;
const PT_LEAD_OFF: u32 = 1 << 3;
const PT_SIGNAL_INVALID: u32 = 1 << 4;
const PT_HR_LIMIT: u32 = 1 << 5;
const PT_SPO2_LOW: u32 = 1 << 6;
const PT_BLINK: u32 = 1 << 7;

fn set_patient(ui: &MainWindow, p: &RichUiPatient) {
    ui.set_hr(p.hr);
    ui.set_hr_valid(p.flags & PT_HR_VALID != 0);
    ui.set_spo2(p.spo2);
    ui.set_spo2_valid(p.flags & PT_SPO2_VALID != 0);
    ui.set_resp(p.resp);
    ui.set_resp_valid(p.flags & PT_RESP_VALID != 0);
    ui.set_lead_off(p.flags & PT_LEAD_OFF != 0);
    ui.set_signal_invalid(p.flags & PT_SIGNAL_INVALID != 0);
    ui.set_hr_limit(p.flags & PT_HR_LIMIT != 0);
    ui.set_spo2_low(p.flags & PT_SPO2_LOW != 0);
    ui.set_blink(p.flags & PT_BLINK != 0);
    ui.set_lead_mask(p.lead_mask);
    ui.set_cursor_x(p.cursor_x);
    ui.set_uptime_secs((p.time_ms / 1000) as i32);
    ui.set_frame(p.frame as i32);
}

// ---------------------------------------------------------------------------
// The C API (rich_ui_slint.h)
// ---------------------------------------------------------------------------

/// The platform and the component, the car at rest, at Slint clock 0.
#[no_mangle]
pub extern "C" fn rich_ui_slint_init(get_proc: GetProc, width: u32, height: u32) -> i32 {
    state().clock_ms = 0;
    let rc = ensure_ui(get_proc, width, height);
    if rc != 0 {
        line!("rich_ui: init: rc {rc}, {}", rc_what(rc));
        return rc;
    }
    // the animations' start is the clock at the change: 0
    slint::platform::update_timers_and_animations();
    if let Some(ui) = state().ui.as_ref() {
        set_vehicle(ui, &AT_REST, 0);
    }
    0
}

/// 0 the meter cluster, 1 the medical monitor; anything else is the cluster.
#[no_mangle]
pub extern "C" fn rich_ui_slint_set_scene(scene: i32) {
    if let Some(ui) = state().ui.as_ref() {
        ui.set_scene(if scene == 1 { 1 } else { 0 });
    }
}

/// # Safety
/// `v` is null (ignored) or points at a whole `struct cluster_vehicle_state`.
#[no_mangle]
pub unsafe extern "C" fn rich_ui_slint_set_vehicle(v: *const ClusterVehicle, frame: u32) {
    // SAFETY: the caller's contract.
    let (Some(ui), Some(v)) = (state().ui.as_ref(), unsafe { v.as_ref() }) else {
        return;
    };
    set_vehicle(ui, v, frame);
}

/// # Safety
/// `p` is null (ignored) or points at a whole `struct rich_ui_patient`.
#[no_mangle]
pub unsafe extern "C" fn rich_ui_slint_set_patient(p: *const RichUiPatient) {
    // SAFETY: the caller's contract.
    let (Some(ui), Some(p)) = (state().ui.as_ref(), unsafe { p.as_ref() }) else {
        return;
    };
    set_patient(ui, p);
}

/// # Safety
/// `commands` is a NUL-terminated string, readable for the call.
#[no_mangle]
pub unsafe extern "C" fn rich_ui_slint_set_wave(channel: i32, commands: *const c_char) -> i32 {
    let Some(ui) = state().ui.as_ref() else {
        return 1;
    };
    if commands.is_null() {
        return 2;
    }
    // SAFETY: the caller's contract.
    let s = match unsafe { CStr::from_ptr(commands) }.to_str() {
        Ok(s) => slint::SharedString::from(s),
        Err(_) => return 2,
    };
    match channel {
        0 => ui.set_wave0(s),
        1 => ui.set_wave1(s),
        2 => ui.set_wave2(s),
        3 => ui.set_wave3(s),
        4 => ui.set_wave4(s),
        _ => return 3,
    }
    0
}

/// One frame into the current GL context at Slint clock `clock_ms`.
#[no_mangle]
pub extern "C" fn rich_ui_slint_render(get_proc: GetProc, width: u32, height: u32, clock_ms: u32) -> i32 {
    let rc = ensure_ui(get_proc, width, height);
    if rc != 0 {
        line!("rich_ui: render: rc {rc}, {}", rc_what(rc));
        return rc;
    }
    let st = state();
    st.clock_ms = clock_ms as u64;
    let Some(adapter) = st.adapter.clone() else {
        line!("rich_ui: render: rc 4, {}", rc_what(4));
        return 4;
    };
    adapter.renderer.set_skip_window_clear(true);
    let n = st.renders;
    st.renders = n.saturating_add(1);
    clear_window(get_proc, n < STENCIL_CLEARS);
    slint::platform::update_timers_and_animations();
    if adapter.renderer.render().is_err() {
        line!("rich_ui: render at {clock_ms} ms: rc 5, {}", rc_what(5));
        return 5;
    }
    0
}
