#pragma once

// Single source of truth for corner radii, shared by the D3D glass shader
// (compiled with DXC) and the C++ host. Units are points (px at 1x); both
// sides multiply by the display scale factor.
#define DOCK_CORNER_RADIUS_PT 20.0f

// Ink color for dock/popup glyphs and light-surface text: #212224.
// Consumers pick channel slots explicitly: popup DIB buffers are BGR-ordered,
// the GPU icon atlas is RGB-ordered.
#define DOCK_INK_R 33
#define DOCK_INK_G 34
#define DOCK_INK_B 36

// Dock-face chrome (Start/Search/clock/tray glyphs) is baked LIGHT and remapped
// in IconPS from wallpaper luma so it stays readable on dark glass. Quick /
// Dock Settings flyout text uses the same AdaptiveChromeInk cut via
// Renderer::SampleAdaptiveChromeInk.
#define DOCK_CHROME_INK_R 245
#define DOCK_CHROME_INK_G 245
#define DOCK_CHROME_INK_B 247

// Dock face tone map (linear lift). Matched to the macOS dock bar:
//   backdrop #000000 -> face #4b4b4b
//   backdrop #ffffff -> face #e1e1e1
// face = lerp(OVER_BLACK, OVER_WHITE, vibrantBackdrop). Dock only (GlassPS);
// panels use DOCK_PANEL_FACE_* and the CPU popup baker.
#define DOCK_FACE_OVER_BLACK (75.0f / 255.0f)
#define DOCK_FACE_OVER_WHITE (225.0f / 255.0f)
// Glass body color for rim/specular accents (dock and panels).
#define DOCK_FROST_OVER_WHITE (225.0f / 255.0f)
// Backdrop saturation boost under the dock face (Apple vibrancy).
#define DOCK_VIBRANCY 1.45f

// Legacy popup alpha floor. FrostAmount lerps toward 1 so the plate is opaque
// at full frost (same rule as the dock). Tint/mix kept for any residual refs.
#define DOCK_GLASS_TINT 0.829f
#define DOCK_GLASS_MIX 0.85f
#define DOCK_GLASS_ALPHA 0.97f

// Panel (Quick Settings / Dock Settings / context) - neutral dark glass.
// Charcoal plate (pre-sage Concept A+D) so live capture+blur reads without a
// sage wash. Dock bar keeps DOCK_FACE_* above; GlassPS branches on DOCK_FX_PANEL.
// Context stays opaque (DOCK_PANEL_GLASS_ALPHA). Quick Settings and Dock
// Settings are DOCK_QS_SETTINGS_GLASS_ALPHA.
#define DOCK_PANEL_FACE_OVER_BLACK (26.0f / 255.0f)  // ~#1a1a1a charcoal
#define DOCK_PANEL_FACE_OVER_WHITE (68.0f / 255.0f)  // ~#444444 over light WP
// Light chrome ink on dark plate (forest sage ink is unreadable here).
#define DOCK_PANEL_INK_R DOCK_CHROME_INK_R
#define DOCK_PANEL_INK_G DOCK_CHROME_INK_G
#define DOCK_PANEL_INK_B DOCK_CHROME_INK_B
// Legacy icon-plate (unused by QS tiles since 1.1.57; kept for reference).
#define DOCK_PANEL_ICON_R 94
#define DOCK_PANEL_ICON_G 127
#define DOCK_PANEL_ICON_B 108
// Toggles + frost slider / QS tile + action accent (#98A869 olive sage).
#define DOCK_PANEL_TOGGLE_R 152
#define DOCK_PANEL_TOGGLE_G 168
#define DOCK_PANEL_TOGGLE_B 105
// Milk floor for charcoal plate readability (same as 1.1.52 dark glass).
#define DOCK_PANEL_PLATE_MIX_FLOOR 0.62f
// Floor frost for mica radii / blur so wallpaper detail dissolves under glyphs.
#define DOCK_PANEL_FROST_BLUR_FLOOR 0.45f
// Context menu stays fully opaque. Quick Settings and Dock Settings use
// DOCK_QS_SETTINGS_GLASS_ALPHA so a little of the live desktop shows through.
#define DOCK_PANEL_GLASS_ALPHA 1.0f
#define DOCK_QS_SETTINGS_GLASS_ALPHA 0.95f
// Text panels (Quick Settings / Dock Settings). The dock face veil is too
// clear for labels: crush the backdrop into a dark band, keep a frost floor
// so detail dissolves, and bend only the outer rim.
#define DOCK_TEXT_PANEL_FACE_OVER_BLACK (18.0f / 255.0f)
#define DOCK_TEXT_PANEL_FACE_OVER_WHITE (40.0f / 255.0f)
// Light-mode veil for the same panels. Still crushed so wallpaper cannot
// compete with labels; scene0.w selects this over the dark pair.
#define DOCK_TEXT_PANEL_LIGHT_OVER_BLACK (228.0f / 255.0f)
#define DOCK_TEXT_PANEL_LIGHT_OVER_WHITE (247.0f / 255.0f)
#define DOCK_TEXT_PANEL_PLATE_MIX_FLOOR 0.82f
#define DOCK_TEXT_PANEL_FROST_FLOOR 0.85f
#define DOCK_TEXT_PANEL_BEVEL_PT 12.0f

// Drop-shadow margin around the dock pill, shared by layout (window
// inflation, input-region inset, popup anchors) and the glass shader (pill
// inset, shadow band). Device px at 1x; both sides scale by display DPI.
#define DOCK_SHADOW_MARGIN_PT 18.0f

// Glass effect toggles packed into scene1.x (float-stored bitmask).
// DockRenderState composes these from the DockConfig bools; GlassPS
// decodes with FxEnabled(). All on = current look.
// Layout: bits 0-7 FX toggles, 8-13 halo icon count, 14 PANEL, 15 DOCK_FACE,
// 16-23 frost.
// Total stays below 2^24 so every bit survives the CPU float store exactly.
#define DOCK_FX_RIM 1
#define DOCK_FX_LENS 2
#define DOCK_FX_DISPERSION 4
#define DOCK_FX_BLUR 8
#define DOCK_FX_TINT 16
#define DOCK_FX_SPECULAR 32
#define DOCK_FX_SHADOW 64
#define DOCK_FX_THICKNESS 128
#define DOCK_FX_ALL 255
// Menu/popup plates: same GlassPS path, but no dock shadow margin ring.
// Bit 14 (not bit 24): bit 24 pushed the packed float into ULP=2 range and
// destroyed rim/lens/specular flags on every popup bake.
#define DOCK_FX_PANEL 0x4000u
// Quick Settings carries an explicit transparent margin so the shader can
// draw the soft outer shadow without tinting square HWND corner wedges.
#define DOCK_FX_POPUP_SHADOW 0x100u
// Hover labels: PANEL plate uses the dock bar face tonemap (not charcoal /
// text-panel crush). scene2.w can milk the plate further for legibility.
#define DOCK_FX_LABEL_FACE 0x200u
// With PANEL: use the dock's face tone map, rim and blur instead of the
// charcoal plate (Quick Settings / Dock Settings).
#define DOCK_FX_DOCK_FACE 0x8000u
// macOS 26 Control Centre material for Quick Settings (panel + per-tile glass
// shapes read from the panel instance buffer; see CcGlass in Shaders.hlsl).
// Halo bits 8-13 are unused for panels, so bit 10 is free.
#define DOCK_FX_CC 0x400u
// With DOCK_FX_CC: exact macOS 26 Tahoe Control Centre dark liquid glass
// (floating smoked-glass modules, crisp bevel refraction, diagonal specular
// rim, inner bevel glow, and soft drop shadow).
#define DOCK_FX_CC_LIQUID 0x1000u
// With PANEL | DOCK_FACE: macOS Spotlight material for the Search panel - the
// dock silhouette with a wide frost (per-pass sigma = SPOTLIGHT_BLUR_PX / 2,
// full 5H + 5V stack), 180% vibrancy and the system light/dark fill (scene0.w).
#define DOCK_FX_SPOTLIGHT 0x800u
#define DOCK_SPOTLIGHT_BLUR_PX 24.0f
#define DOCK_SPOTLIGHT_SATURATION 1.8f
#define DOCK_SPOTLIGHT_LIGHT_FILL 0.965f
#define DOCK_SPOTLIGHT_LIGHT_ALPHA 0.72f
#define DOCK_SPOTLIGHT_DARK_FILL 0.118f
#define DOCK_SPOTLIGHT_DARK_ALPHA 0.70f

// macOS 26 (Tahoe) Liquid Glass dock material, measured from
// DesignLibrary.GlassMaterialProvider.Configuration.dock (NSGlassEffectView
// variant 10 + CASDFKeyFillHighlightEffect + vibrantColorMatrix) on macOS 26.7.3.
#define DOCK_MACOS_GLASS_BLUR_MIN_PT 5.0f
#define DOCK_MACOS_GLASS_BLUR_MAX_PT 10.0f
#define DOCK_MACOS_GLASS_BLUR_SIGMA_SCALE 2.35f
#define DOCK_MACOS_GLASS_REFRACT_H_RATIO 0.25f
#define DOCK_MACOS_GLASS_REFRACT_H_MAX_PT 20.0f
#define DOCK_MACOS_GLASS_REFRACT_AMT_RATIO 0.80f
#define DOCK_MACOS_GLASS_REFRACT_AMT_MAX_PT 60.0f
#define DOCK_MACOS_GLASS_REFRACT_OPACITY 0.30f
#define DOCK_MACOS_GLASS_VIBRANCY (4.0f / 3.0f)
#define DOCK_MACOS_GLASS_LIGHT_BLACK 0.20f
#define DOCK_MACOS_GLASS_LIGHT_WHITE 0.95f
#define DOCK_MACOS_GLASS_LIGHT_FILL_A 0.10f
#define DOCK_MACOS_GLASS_DARK_BLACK 0.05f
#define DOCK_MACOS_GLASS_DARK_WHITE 0.80f
#define DOCK_MACOS_GLASS_DARK_FILL_A 0.05f
#define DOCK_MACOS_GLASS_SHADOW_OFFSET_Y_PT 6.0f
#define DOCK_MACOS_GLASS_SHADOW_ALPHA 0.12f
