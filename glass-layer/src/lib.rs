use std::sync::OnceLock;

use rust_glass::headless::Headless;
use rust_glass::prelude::*;

const W: u32 = 240;
const H: u32 = 80;
const STYLE_COUNT: usize = 3;

static PLATES: [OnceLock<Vec<u8>>; STYLE_COUNT] =
    [OnceLock::new(), OnceLock::new(), OnceLock::new()];
static START: OnceLock<()> = OnceLock::new();

struct Plate(usize);

impl App for Plate {
    fn update(&mut self, ctx: &mut Context, _: &FrameInfo) {
        let surface = ctx.screen;
        ctx.background().gradient(
            surface, 0.0, Color::hex(0x576275), Color::hex(0x141A25), vec2(0.0, 1.0),
        );
        let mut material = ctx.theme.thick;
        material.shadow = 0.0;
        material.tint = Some(Color::hex(if self.0 == 1 { 0x8795AC } else { 0x363E4D }));
        let corner = if self.0 == 2 { Corner::Radius(12.0) } else { Corner::Capsule };
        Panel::new("plate", surface).material(material).corner(corner).show(ctx, |_| {});
    }
}

fn render_plates() {
    let mut headless = match Headless::new(W, H, 1.0) {
        Ok(headless) => headless,
        Err(error) => {
            eprintln!("rust-glass controls: {error}");
            return;
        }
    };
    headless.set_full_redraw(true);
    headless.ctx.theme.dark = true;
    for (style, plate) in PLATES.iter().enumerate() {
        headless.step(&mut Plate(style), 1.0 / 60.0, &[]);
        let mut pixels = headless.pixels();
        for pixel in pixels.chunks_exact_mut(4) {
            pixel.swap(0, 2);
            pixel[3] = 255;
        }
        let _ = plate.set(pixels);
    }
}

/// Returns an immutable 240×80 BGRA bitmap, or null until the render worker
/// has produced it. The pointer remains valid for the lifetime of the DLL.
#[no_mangle]
pub extern "C" fn apple_glass_plate(style: u32) -> *const u8 {
    START.get_or_init(|| {
        let _ = std::thread::Builder::new().name("rust-glass-plates".into()).spawn(render_plates);
    });
    PLATES.get(style as usize).and_then(OnceLock::get).map_or(std::ptr::null(), |p| p.as_ptr())
}
