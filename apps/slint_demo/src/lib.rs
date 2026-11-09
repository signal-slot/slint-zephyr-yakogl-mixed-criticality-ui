// SPDX-License-Identifier: Apache-2.0
//
// Slint rich-UI application for the platform.
//
// no_std, no threads, no kernel symbols: everything the app needs comes from
// the platform's capability system calls (through the C shim in sdk/runtime) and
// from the app's own heap partition.  Rendering uses Slint's software
// renderer directly into the app surface handed out by the Supervisor.
//
// Faults are real: `range_index` divides the distance driven by the fuel
// left in the tank; Rust's checked integer division panics at 0 L, the
// panic handler logs and executes BRK, and the Supervisor terminates only
// this app.
#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use alloc::rc::Rc;
use core::alloc::{GlobalAlloc, Layout};
use core::cell::RefCell;
use core::fmt::Write;
use slint::platform::software_renderer::{MinimalSoftwareWindow, RepaintBufferType, Rgb565Pixel};
use slint::platform::{Platform, PointerEventButton, WindowAdapter, WindowEvent};
use slint::{LogicalPosition, PhysicalSize};

slint::include_modules!();

// ---- ABI mirrors of include/cluster/abi.h ----

#[repr(C)]
pub struct AppContext {
    abi_major: u32,
    abi_minor: u32,
    app_id: [u8; 32],
    version: [u32; 3],
    capabilities: u64,
    heap_base: *mut u8,
    heap_size: usize,
    restart_count: u32,
    last_fault_reason: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct SurfaceInfo {
    pixels: usize,
    width: u32,
    height: u32,
    stride_bytes: u32,
    format: u32,
    size_bytes: u32,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct InputEvent {
    type_: u32,
    x: i32,
    y: i32,
    code: u32,
    timestamp_ms: u64,
}

#[repr(C, packed)]
#[derive(Default, Clone, Copy)]
pub struct SensorValue {
    value: i32,
    flags: u32,
    timestamp_ms: u64,
}

const EV_VSYNC: u32 = 1 << 0;
const EV_INPUT: u32 = 1 << 1;
const EV_SENSOR: u32 = 1 << 2;
const EV_TERMINATE: u32 = 1 << 31;
const TOUCH_DOWN: u32 = 1;
const TOUCH_MOVE: u32 = 2;
const TOUCH_UP: u32 = 3;
const SENSOR_VALID: u32 = 1;
const SENSOR_SPEED: u32 = 0;
const SENSOR_FUEL_ML: u32 = 2;
const SENSOR_TRIP_M: u32 = 5;
const SENSOR_HR: u32 = 8;

extern "C" {
    fn mcui_malloc(n: usize) -> *mut u8;
    fn mcui_free(p: *mut u8);
    fn mcui_trap(why: *const u8) -> !;
    fn rt_heap_init(ctx: *const AppContext);
    fn rt_surface_get(info: *mut SurfaceInfo) -> i32;
    fn rt_surface_present(seq: u32) -> i32;
    fn rt_input_read(ev: *mut InputEvent) -> i32;
    fn rt_sensor_read(id: u32, out: *mut SensorValue) -> i32;
    fn rt_time_get() -> u64;
    fn rt_wait(mask: u32, timeout_ms: u32) -> u32;
    fn rt_log(msg: *const u8, len: usize) -> i32;
}

// ---- allocator on top of the SDK heap (16-byte aligned blocks) ----

struct McuiAlloc;

unsafe impl GlobalAlloc for McuiAlloc {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        let align = l.align().max(16);
        let raw = mcui_malloc(l.size() + align + 16);
        if raw.is_null() {
            return raw;
        }
        let addr = (raw as usize + 16 + align - 1) & !(align - 1);
        *((addr - 8) as *mut usize) = raw as usize;
        addr as *mut u8
    }
    unsafe fn dealloc(&self, p: *mut u8, _l: Layout) {
        let raw = *((p as usize - 8) as *const usize);
        mcui_free(raw as *mut u8);
    }
}

#[global_allocator]
static ALLOC: McuiAlloc = McuiAlloc;

// ---- logging and panics ----

struct LogBuf {
    buf: [u8; 120],
    len: usize,
}

impl Write for LogBuf {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        for &b in s.as_bytes() {
            if self.len < self.buf.len() {
                self.buf[self.len] = b;
                self.len += 1;
            }
        }
        Ok(())
    }
}

fn log(args: core::fmt::Arguments) {
    let mut b = LogBuf { buf: [0; 120], len: 0 };
    let _ = b.write_fmt(args);
    unsafe {
        rt_log(b.buf.as_ptr(), b.len);
    }
}

macro_rules! applog {
    ($($t:tt)*) => { log(format_args!($($t)*)) };
}

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    applog!("panic: {}", info);
    unsafe { mcui_trap(b"rust panic\0".as_ptr()) }
}

// ---- Slint platform ----

struct McuiPlatform {
    window: RefCell<Option<Rc<MinimalSoftwareWindow>>>,
    start_ms: u64,
}

impl Platform for McuiPlatform {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, slint::PlatformError> {
        let window = MinimalSoftwareWindow::new(RepaintBufferType::ReusedBuffer);
        self.window.replace(Some(window.clone()));
        Ok(window)
    }

    fn duration_since_start(&self) -> core::time::Duration {
        let now = unsafe { rt_time_get() };
        core::time::Duration::from_millis(now.saturating_sub(self.start_ms))
    }
}

fn sensor(id: u32) -> (i32, bool) {
    let mut v = SensorValue::default();
    let rc = unsafe { rt_sensor_read(id, &mut v) };
    let value = v.value;
    let flags = v.flags;
    (value, rc == 0 && (flags & SENSOR_VALID) != 0)
}

#[no_mangle]
pub extern "C" fn cluster_app_main(ctx: *const AppContext) -> i32 {
    unsafe { rt_heap_init(ctx) };
    let (restart, heap) = unsafe { ((*ctx).restart_count, (*ctx).heap_size) };
    applog!("slint demo start: restart {} heap {} B", restart, heap);

    let mut surf = SurfaceInfo::default();
    if unsafe { rt_surface_get(&mut surf) } != 0 {
        applog!("no display capability");
        return 1;
    }
    let stride = (surf.stride_bytes / 2) as usize;
    let pixels: &mut [Rgb565Pixel] =
        unsafe { core::slice::from_raw_parts_mut(surf.pixels as *mut Rgb565Pixel, stride * surf.height as usize) };

    let platform = Box::new(McuiPlatform {
        window: RefCell::new(None),
        start_ms: unsafe { rt_time_get() },
    });
    let window_cell = &platform.window as *const RefCell<Option<Rc<MinimalSoftwareWindow>>>;
    slint::platform::set_platform(platform).expect("platform");

    let ui = MainWindow::new().expect("ui");
    let window = unsafe { (*window_cell).borrow().clone().expect("window") };
    window.set_size(PhysicalSize::new(surf.width, surf.height));
    ui.show().expect("show");
    applog!("slint window {}x{} ready", surf.width, surf.height);

    let mut frame: u32 = 0;
    let mut pressed = false;
    loop {
        slint::platform::update_timers_and_animations();

        let ev = unsafe { rt_wait(EV_VSYNC | EV_INPUT | EV_SENSOR | EV_TERMINATE, 50) };
        if ev & EV_TERMINATE != 0 {
            applog!("terminate requested");
            return 0;
        }

        // input: touch events -> pointer events
        let mut e = InputEvent::default();
        while unsafe { rt_input_read(&mut e) } == 1 {
            let position = LogicalPosition::new(e.x as f32, e.y as f32);
            let button = PointerEventButton::Left;
            let wev = match e.type_ {
                TOUCH_DOWN => {
                    pressed = true;
                    WindowEvent::PointerPressed { position, button }
                }
                TOUCH_MOVE if pressed => WindowEvent::PointerMoved { position },
                TOUCH_UP => {
                    pressed = false;
                    WindowEvent::PointerReleased { position, button }
                }
                _ => continue,
            };
            let release = matches!(wev, WindowEvent::PointerReleased { .. });
            window.dispatch_event(wev);
            if release {
                window.dispatch_event(WindowEvent::PointerExited);
            }
        }

        // platform data (read-only, published by the R5F)
        let (speed, _) = sensor(SENSOR_SPEED);
        let (fuel, fuel_valid) = sensor(SENSOR_FUEL_ML);
        let (trip, trip_valid) = sensor(SENSOR_TRIP_M);
        let (hr, hr_valid) = sensor(SENSOR_HR);
        ui.set_speed_x10(speed);
        ui.set_fuel_ml(fuel);
        ui.set_fuel_valid(fuel_valid);
        ui.set_hr(hr);
        ui.set_hr_valid(hr_valid);
        if fuel_valid && trip_valid {
            // metres per litre left in the tank: a real division by the real fuel value
            let trip_m = trip.min(2_000_000);
            ui.set_range_index(trip_m * 1000 / fuel);
        }
        ui.set_frame(frame as i32);

        let drawn = window.draw_if_needed(|renderer| {
            renderer.render(pixels, stride);
        });
        if drawn || ev & EV_VSYNC != 0 {
            unsafe { rt_surface_present(frame) };
        }
        if frame % 60 == 0 {
            applog!("frame {} taps {} hr {} fuel {}", frame, ui.get_taps(), hr, fuel);
        }
        frame = frame.wrapping_add(1);
    }
}
