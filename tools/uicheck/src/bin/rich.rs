// SPDX-License-Identifier: Apache-2.0
//! The rich UI (the A53's Slint program: the meter cluster or the medical
//! monitor), rendered headless on this machine.
//!
//! Slint's FemtoVG OpenGL renderer over an EGL pbuffer (Mesa surfaceless /
//! llvmpipe preferred, the default display as a fallback), read back with
//! glReadPixels and written as a PNG. No window is ever created, so it runs
//! under a plain shell with no display.
//!
//! It renders the design at the panel size the layout was generated for, which
//! is the thing being checked: the cluster has to fill the panel, not sit in
//! the corner of it.
//!
//!   UICHECK_W / UICHECK_H   panel size
//!   UICHECK_STANDALONE      1: also draw the safe core's elements (the demo
//!                           build); 0: leave them out (the product build)
//!   UICHECK_SCENE           0: the meter cluster, 1: the medical monitor
//!   UICHECK_APP_DRAWS_FUEL  the design's app-draws-fuel, where it has one
//!                           (this repository's design; yakogl's draws the
//!                           gauge always)
//!   UICHECK_OUT             where to write the PNG
use std::cell::RefCell;
use std::ffi::{c_void, CStr};
use std::num::NonZeroU32;
use std::rc::{Rc, Weak};

use i_slint_renderer_femtovg::opengl::OpenGLInterface;
use i_slint_renderer_femtovg::FemtoVGOpenGLRenderer;
use khronos_egl as egl;
use slint::platform::{Platform, Renderer, WindowAdapter};
use slint::{ComponentHandle, PhysicalSize, PlatformError, Window};

include!(env!("UICHECK_CLUSTER_RS"));

const EGL_PLATFORM_SURFACELESS_MESA: egl::Enum = 0x31DD;

type Egl = egl::DynamicInstance<egl::EGL1_5>;
type BoxErr = Box<dyn std::error::Error + Send + Sync>;

struct GlCtx {
    egl: Rc<Egl>,
}
unsafe impl OpenGLInterface for GlCtx {
    fn ensure_current(&self) -> Result<(), BoxErr> {
        Ok(())
    }
    fn swap_buffers(&self) -> Result<(), BoxErr> {
        Ok(())
    }
    fn resize(&self, _w: NonZeroU32, _h: NonZeroU32) -> Result<(), BoxErr> {
        Ok(())
    }
    fn get_proc_address(&self, name: &CStr) -> *const c_void {
        self.egl
            .get_proc_address(name.to_str().unwrap())
            .map(|f| f as *const c_void)
            .unwrap_or(std::ptr::null())
    }
}

struct Adapter {
    window: Window,
    renderer: FemtoVGOpenGLRenderer,
    size: PhysicalSize,
}
impl WindowAdapter for Adapter {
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

thread_local! { static ADAPTER: RefCell<Option<Rc<Adapter>>> = const { RefCell::new(None) }; }

struct Plat {
    egl: Rc<Egl>,
    size: PhysicalSize,
}
impl Platform for Plat {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        let renderer = FemtoVGOpenGLRenderer::new(GlCtx { egl: self.egl.clone() })?;
        let size = self.size;
        let a = Rc::new_cyclic(|w: &Weak<Adapter>| Adapter {
            window: Window::new(w.clone()),
            renderer,
            size,
        });
        ADAPTER.with(|s| *s.borrow_mut() = Some(a.clone()));
        Ok(a)
    }
}

fn init_egl() -> (Rc<Egl>, egl::Display) {
    let egl = Rc::new(unsafe { Egl::load_required().expect("libEGL") });
    let dpy = unsafe {
        egl.get_platform_display(
            EGL_PLATFORM_SURFACELESS_MESA,
            egl::DEFAULT_DISPLAY,
            &[egl::ATTRIB_NONE],
        )
    }
    .ok()
    .filter(|d| egl.initialize(*d).is_ok())
    .or_else(|| {
        eprintln!("surfaceless display unavailable, falling back to the default display");
        let d = unsafe { egl.get_display(egl::DEFAULT_DISPLAY) }?;
        egl.initialize(d).ok()?;
        Some(d)
    })
    .expect("no EGL display");
    eprintln!(
        "EGL vendor: {:?} version: {:?}",
        egl.query_string(Some(dpy), egl::VENDOR).ok(),
        egl.query_string(Some(dpy), egl::VERSION).ok()
    );
    (egl, dpy)
}

fn env_u32(name: &str, default: u32) -> u32 {
    std::env::var(name).ok().and_then(|v| v.parse().ok()).unwrap_or(default)
}

fn main() {
    let w = env_u32("UICHECK_W", 1280);
    let h = env_u32("UICHECK_H", 800);
    let standalone = env_u32("UICHECK_STANDALONE", 1) != 0;
    let out_path = std::env::var("UICHECK_OUT").unwrap_or_else(|_| "rich.png".into());

    let (egl, dpy) = init_egl();
    let attrs = [
        egl::RED_SIZE, 8, egl::GREEN_SIZE, 8, egl::BLUE_SIZE, 8, egl::ALPHA_SIZE, 8,
        egl::STENCIL_SIZE, 8, egl::DEPTH_SIZE, 0,
        egl::RENDERABLE_TYPE, egl::OPENGL_ES2_BIT, egl::SURFACE_TYPE, egl::PBUFFER_BIT,
        egl::NONE,
    ];
    let cfg = egl.choose_first_config(dpy, &attrs).expect("choose config").expect("no config");
    egl.bind_api(egl::OPENGL_ES_API).unwrap();
    let ctx = egl
        .create_context(dpy, cfg, None, &[egl::CONTEXT_CLIENT_VERSION, 2, egl::NONE])
        .expect("context");
    let surf = egl
        .create_pbuffer_surface(dpy, cfg, &[egl::WIDTH, w as i32, egl::HEIGHT, h as i32, egl::NONE])
        .expect("pbuffer");
    egl.make_current(dpy, Some(surf), Some(surf), Some(ctx)).expect("make current");
    let read_pixels: unsafe extern "C" fn(i32, i32, i32, i32, u32, u32, *mut c_void) =
        unsafe { std::mem::transmute(egl.get_proc_address("glReadPixels").expect("glReadPixels")) };
    let get_string: unsafe extern "C" fn(u32) -> *const i8 =
        unsafe { std::mem::transmute(egl.get_proc_address("glGetString").expect("glGetString")) };
    eprintln!("GL: {:?}", unsafe { CStr::from_ptr(get_string(0x1F02)) });

    let size = PhysicalSize::new(w, h);
    slint::platform::set_platform(Box::new(Plat { egl: egl.clone(), size })).unwrap();
    let ui = MainWindow::new().expect("component");
    // The pose the reference grid is generated in; gc_slint's reference_vehicle()
    // puts the UI in the same one, so a board frame and this render compare.
    ui.set_speed_x10(1234);
    ui.set_rpm(3200);
    ui.set_fuel_ml(27500);
    ui.set_tank_ml(45000);
    ui.set_trip_m(12340);
    ui.set_trip_valid(true);
    ui.set_odo_m(123456);
    ui.set_gear(3);
    ui.set_engine_on(true);
    ui.set_lights(true);
    ui.set_turn_left(true);
    ui.set_uptime_secs(754);
    ui.set_frame(42);
    ui.set_standalone(standalone);
    #[cfg(uicheck_app_draws_fuel)]
    ui.set_app_draws_fuel(env_u32("UICHECK_APP_DRAWS_FUEL", 0) != 0);
    // The medical monitor in the pose safety.rs puts the safety layer in: every
    // vital valid, the SpO2 below its limit (its value red), no alarm flash.
    let scene = env_u32("UICHECK_SCENE", 0) as i32;
    ui.set_scene(scene);
    ui.set_hr(72);
    ui.set_hr_valid(true);
    ui.set_spo2(91);
    ui.set_spo2_valid(true);
    ui.set_spo2_low(true);
    ui.set_resp(16);
    ui.set_resp_valid(true);
    ui.set_blink(false);
    ui.set_lead_mask(7);
    ui.set_cursor_x(400);
    for ch in 0..5 {
        let w = wave(ch);
        match ch {
            0 => ui.set_wave0(w),
            1 => ui.set_wave1(w),
            2 => ui.set_wave2(w),
            3 => ui.set_wave3(w),
            _ => ui.set_wave4(w),
        }
    }
    for (k, v) in std::env::vars() {
        match k.as_str() {
            "CL_RPM" => ui.set_rpm(v.parse().unwrap()),
            "CL_SPEED_X10" => ui.set_speed_x10(v.parse().unwrap()),
            "CL_FUEL_LOW" => ui.set_fuel_low(v == "1"),
            "CL_ENGINE_WARN" => ui.set_engine_warn(v == "1"),
            _ => {}
        }
    }
    ui.window().set_size(size);
    ui.show().unwrap();
    let adapter = ADAPTER.with(|s| s.borrow().clone()).expect("adapter");
    // the gauge fractions ease in over 150 ms: render once to start the animation,
    // let it finish, then render the settled frame
    adapter.renderer.render().expect("render");
    std::thread::sleep(std::time::Duration::from_millis(400));
    slint::platform::update_timers_and_animations();
    adapter.renderer.render().expect("render");

    let mut px = vec![0u8; (w * h * 4) as usize];
    unsafe { read_pixels(0, 0, w as i32, h as i32, 0x1908, 0x1401, px.as_mut_ptr() as *mut c_void) };
    // GL rows are bottom-up
    let mut out = Vec::with_capacity(px.len());
    for row in (0..h as usize).rev() {
        out.extend_from_slice(&px[row * (w as usize) * 4..(row + 1) * (w as usize) * 4]);
    }
    let f = std::fs::File::create(&out_path).unwrap();
    let mut enc = png::Encoder::new(std::io::BufWriter::new(f), w, h);
    enc.set_color(png::ColorType::Rgba);
    enc.set_depth(png::BitDepth::Eight);
    enc.write_header().unwrap().write_image_data(&out).unwrap();
    eprintln!("wrote {out_path} ({w}x{h}, scene={scene}, standalone={standalone})");
}

/// A stand-in waveform for one channel, as SVG path commands in the channel's
/// MD_WAVE_CMD_W x 100 viewbox (UICHECK_WAVE_W, the layout's; what rich_ui.c
/// builds from the R5F's ECG stream): an
/// ECG-like beat every 170 px on channels 0-2, a pulse on 3, a slow sine on 4,
/// with the sweep's gap after the cursor at 400.
fn wave(ch: usize) -> slint::SharedString {
    let mut out = String::new();
    let mut open = false;
    let ww = env_u32("UICHECK_WAVE_W", 728) as i32;
    for x in 0..ww {
        if (400..410).contains(&x) {
            open = false;
            continue;
        }
        let t = x % 170;
        let y = match ch {
            0..=2 => {
                let k = [1.0, 1.4, 0.6][ch];
                let v = match t {
                    20..=30 => -6.0 * ((t - 20) as f32 / 10.0 * std::f32::consts::PI).sin(),
                    50..=53 => 8.0,
                    54..=58 => -38.0 * k,
                    59..=62 => 14.0,
                    100..=125 => -10.0 * ((t - 100) as f32 / 25.0 * std::f32::consts::PI).sin(),
                    _ => 0.0,
                };
                64.0 + v
            }
            3 => 70.0 - 30.0 * (-(t as f32) / 45.0).exp() * if t < 8 { t as f32 / 8.0 } else { 1.0 },
            _ => 50.0 - 18.0 * (x as f32 / ww as f32 * 4.0 * std::f32::consts::PI).sin(),
        };
        out.push_str(&format!("{}{} {:.0} ", if open { 'L' } else { 'M' }, x, y.clamp(22.0, 97.0)));
        open = true;
    }
    out.into()
}
