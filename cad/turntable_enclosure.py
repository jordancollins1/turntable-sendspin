import math
import os
import FreeCAD
import Part
import Mesh
from FreeCAD import Vector

# =============================================================================
# Parametric Dimensions (mm) — Screwless Low-Profile YD-ESP32-S3 + 1.9" ST7789
# =============================================================================
OUTER_W = 86.0          # X width (slimmed down without corner screw bosses!)
OUTER_D = 64.0          # Y depth (front=0, rear=OUTER_D)
FRONT_TOE_H = 5.5       # Crisp vertical front nose (no fragile knife edge)
FRONT_H = 30.5          # Dead-flat top (prints cleanly with zero overhangs > 40 deg!)
REAR_H = 30.5           # Completely smooth, seamless flat top
TILT_DEG = 50.0         # 50-deg backward tilt (40-deg viewing angle from horizontal)
WALL = 2.4              # Main shell wall thickness
LID_THICK = 2.2         # Bottom lid thickness
LIP_H = 2.0             # Mating alignment lip height
LIP_CLEAR = 0.25        # FDM mating clearance

# 1.9" ST7789 8-pin SPI Breakout (GMT190-01 / MSP1901: 62.0x29.0mm PCB, 42.72x22.70mm active area)
TFT_WIN_W = 44.0        # Active viewing window width (X)
TFT_WIN_H = 23.4        # Active viewing window height (along tilted face)
TFT_PCB_W = 63.5        # Internal PCB pocket width (+1.5mm tolerance over 62.0mm)
TFT_PCB_H = 30.2        # Internal PCB pocket height (+1.2mm tolerance over 29.0mm)
TFT_HEADER_EXTRA = 5.5  # Extra pocket width on header side (8-pin header + manually soldered GND pin)
TFT_POCKET_DEPTH = 1.2  # Recess into front wall

# YD-ESP32-S3 N16R8 verified specs: 63.6-65.0mm L x 27.8-28.0mm W, 25.4mm pin-row pitch, 2x USB-C
ESP_W = 28.6            # Board width slot (fits 27.8-28.0mm YD-ESP32-S3 & 25.4mm DevKitC-1)
ESP_L = 65.5            # Board length (generous fit for 63.6-65.0mm YD-ESP32-S3 w/ antenna!)
ESP_PIN_CLEAR_Z = 14.5  # Full clearance under PCB for all 44 male pins + DuPont jumpers
ESP_RAIL_Z = LID_THICK + ESP_PIN_CLEAR_Z  # 16.7 mm
ESP_PCB_THICK = 1.7

# ESP32 placement inside enclosure (X lengthwise, USB-C ports exiting right wall)
ESP_X1 = OUTER_W - WALL - 0.2            # 83.4 mm (USB-C shells flush against inner right wall)
ESP_X0 = ESP_X1 - ESP_L                  # 17.9 mm (15.5 mm open Wi-Fi antenna zone on left!)
ESP_Y0 = 28.0                            # Clear of 50-deg tilted ST7789 bezel & SPI wires
ESP_Y1 = ESP_Y0 + ESP_W                  # 56.6 mm (leaves 5.0 mm clear to rear inner wall for snap clips!)
ESP_Y_MID = (ESP_Y0 + ESP_Y1) / 2.0      # 42.3 mm

# Conforming Dual USB-C Pill/Stadium Cutouts (YD-ESP32-S3 COM + USB ports, 13.5-14.0mm pitch)
USBC_PITCH = 13.8       # Center-to-center pitch (covers 13.5-14.0mm batches cleanly)
USBC_Z_CENTER = ESP_RAIL_Z + ESP_PCB_THICK + 1.6  # Center of 3.2mm-tall USB-C shell above PCB
USBC_PORT_W = 10.6      # Inner pill slot width (9.0mm shell + 0.8mm/side tolerance)
USBC_PORT_H = 4.6       # Inner pill slot height (3.2mm shell + 0.7mm/side tolerance)
USBC_BOOT_W = 12.4      # Outer recessed plug-boot pocket width
USBC_BOOT_H = 7.2       # Outer recessed plug-boot pocket height
USBC_BOOT_DEPTH = 1.2   # Recess depth into 2.4mm outer wall (1.2mm thin flange for full plug click!)

# Rear bottom cable strain-relief notch (if routing cut 5-wire USB-B cable cleanly out the back)
CABLE_NOTCH_W = 7.5
CABLE_NOTCH_H = 6.0

# Screwless Snap-Fit Clip Geometry (4 hidden internal clips — zero supports, zero exterior holes!)
SNAP_H = 9.0            # Height of cantilever arm above lid top
SNAP_THICK = 1.5        # Arm wall thickness (flexible in PLA/PETG)
SNAP_W = 9.0            # Clip width
SNAP_BARB = 0.8         # 45-deg triangular retention barb depth
SNAP_Z_BARB = LID_THICK + SNAP_H - 1.8  # Barb center Z (~9.4mm)

# Rubber foot recesses on underside
FOOT_DIA = 8.5
FOOT_DEPTH = 0.7

TILT_RAD = math.radians(TILT_DEG)


def make_wedge_prism(x0, x1, y_front, y_rear, z_bot, z_toe, z_front_top, z_rear_top, tilt_rad):
    dy_f = (z_front_top - z_toe) * math.tan(tilt_rad)
    pts = [
        Vector(x0, y_front, z_bot),
        Vector(x0, y_rear, z_bot),
        Vector(x0, y_rear, z_rear_top),
        Vector(x0, y_front + dy_f, z_front_top),
        Vector(x0, y_front, z_toe),
        Vector(x0, y_front, z_bot),
    ]
    return Part.Face(Part.makePolygon(pts)).extrude(Vector(x1 - x0, 0, 0))


def make_pill_x(x_start, length_x, y_center, z_center, width_y, height_z):
    """Build a stadium / pill-shaped solid extruded along +X (rounded ends in Y-Z plane)."""
    r = height_z / 2.0
    flat_y = max(0.2, width_y - height_z)
    c1 = Part.makeCylinder(r, length_x, Vector(x_start, y_center - flat_y / 2.0, z_center), Vector(1, 0, 0))
    c2 = Part.makeCylinder(r, length_x, Vector(x_start, y_center + flat_y / 2.0, z_center), Vector(1, 0, 0))
    mid = Part.makeBox(length_x, flat_y, height_z, Vector(x_start, y_center - flat_y / 2.0, z_center - r))
    return c1.fuse(c2).fuse(mid).removeSplitter()


def make_snap_barb_y(x0, width_x, y_wall_inner, z_center, depth_y, sign_y):
    """45-deg triangular prism barb along X, protruding in sign_y (+1 toward rear wall) from y_wall_inner."""
    # Profile in Y-Z plane extruded along X
    pts = [
        Vector(x0, y_wall_inner, z_center - depth_y),
        Vector(x0, y_wall_inner + sign_y * depth_y, z_center),
        Vector(x0, y_wall_inner, z_center + depth_y),
        Vector(x0, y_wall_inner, z_center - depth_y),
    ]
    return Part.Face(Part.makePolygon(pts)).extrude(Vector(width_x, 0, 0))


def make_snap_barb_x(y0, width_y, x_wall_inner, z_center, depth_x, sign_x):
    """45-deg triangular prism barb along Y, protruding in sign_x (-1 left / +1 right) from x_wall_inner."""
    pts = [
        Vector(x_wall_inner, y0, z_center - depth_x),
        Vector(x_wall_inner + sign_x * depth_x, y0, z_center),
        Vector(x_wall_inner, y0, z_center + depth_x),
        Vector(x_wall_inner, y0, z_center - depth_x),
    ]
    return Part.Face(Part.makePolygon(pts)).extrude(Vector(0, width_y, 0))


# Snap-clip positions (2 front-side on left/right walls + 2 on rear wall — 100% clear of both PCBs!)
SIDE_SNAP_Y0 = 13.5                     # Front-side clips sit at y=13.5..22.5 (in front of ESP32 y=28!)
REAR_SNAP_X = (14.0, OUTER_W - 14.0 - SNAP_W)  # Rear clips sit at x=14..23 and x=63..72 (clear of cable notch)


def build_housing():
    # 1. Outer low-profile wedge with vertical front toe and COMPLETELY SMOOTH TOP (zero holes!)
    outer = make_wedge_prism(
        0.0, OUTER_W,
        0.0, OUTER_D,
        LID_THICK, FRONT_TOE_H, FRONT_H, REAR_H,
        TILT_RAD,
    )

    # 2. Inner hollow cavity
    z_toe_in = FRONT_TOE_H - WALL * math.tan(TILT_RAD / 2.0)
    cavity = make_wedge_prism(
        WALL, OUTER_W - WALL,
        WALL, OUTER_D - WALL,
        LID_THICK - 0.5, z_toe_in, FRONT_H - WALL, REAR_H - WALL,
        TILT_RAD,
    )
    body = outer.cut(cavity)

    # 3. Bottom alignment step recess for lid lip
    step_inset = WALL - 1.0
    step_cut = Part.makeBox(
        OUTER_W - 2 * step_inset,
        OUTER_D - 2 * step_inset,
        LIP_H + 0.25,
        Vector(step_inset, step_inset, LID_THICK - 0.1),
    )
    body = body.cut(step_cut)

    # 4. Hidden internal snap-fit catch grooves (45-deg V-grooves cut 1.0mm into 2.4mm inner walls -> invisible outside!)
    groove_d = SNAP_BARB + 0.2
    # Left & right front-side snap grooves
    g_left = make_snap_barb_x(SIDE_SNAP_Y0 - 0.5, SNAP_W + 1.0, WALL + 0.1, SNAP_Z_BARB, groove_d, -1.0)
    g_right = make_snap_barb_x(SIDE_SNAP_Y0 - 0.5, SNAP_W + 1.0, OUTER_W - WALL - 0.1, SNAP_Z_BARB, groove_d, +1.0)
    body = body.cut(g_left).cut(g_right)
    # Two rear-wall snap grooves
    for rx in REAR_SNAP_X:
        g_rear = make_snap_barb_y(rx - 0.5, SNAP_W + 1.0, OUTER_D - WALL - 0.1, SNAP_Z_BARB, groove_d, +1.0)
        body = body.cut(g_rear)

    # 5. Internal 1.9" ST7789 bezel frame + chamfered viewing window + header/GND solder relief
    face_len = (FRONT_H - FRONT_TOE_H) / math.cos(TILT_RAD)
    mid_s = face_len * 0.50
    cx = OUTER_W / 2.0
    cy = mid_s * math.sin(TILT_RAD)
    cz = FRONT_TOE_H + mid_s * math.cos(TILT_RAD)
    n_in = Vector(0, math.cos(TILT_RAD), -math.sin(TILT_RAD))
    u_up = Vector(0, math.sin(TILT_RAD), math.cos(TILT_RAD))

    def make_tilted_box(w, h, d, offset_x=0.0, offset_u=0.0, offset_n=0.0):
        box = Part.makeBox(w, d, h, Vector(-w / 2.0, 0.0, -h / 2.0))
        box.rotate(Vector(0, 0, 0), Vector(1, 0, 0), -TILT_DEG)
        box.translate(Vector(cx + offset_x, cy, cz) + u_up * offset_u + n_in * offset_n)
        return box

    pocket_total_w = TFT_PCB_W + TFT_HEADER_EXTRA
    bezel_collar = make_tilted_box(
        pocket_total_w + 3.4,
        TFT_PCB_H + 3.4,
        4.2,
        offset_n=WALL - 0.4,
    ).common(outer)
    body = body.fuse(bezel_collar)

    pcb_pocket = make_tilted_box(
        pocket_total_w,
        TFT_PCB_H,
        7.0,
        offset_n=WALL - TFT_POCKET_DEPTH,
    )
    body = body.cut(pcb_pocket)

    win_offset_x = -TFT_HEADER_EXTRA / 2.0
    screen_window = make_tilted_box(TFT_WIN_W, TFT_WIN_H, WALL + 6.0, offset_x=win_offset_x, offset_n=-2.0)
    body = body.cut(screen_window)

    bevel_window = make_tilted_box(TFT_WIN_W + 2.0, TFT_WIN_H + 2.0, 1.1, offset_x=win_offset_x, offset_n=-0.4)
    body = body.cut(bevel_window)

    # 6. Conforming Dual USB-C Pill Cutouts (COM & USB) with Recessed Outer Plug-Boot Pockets
    for dy in (-USBC_PITCH / 2.0, +USBC_PITCH / 2.0):
        port_y = ESP_Y_MID + dy
        through_pill = make_pill_x(
            OUTER_W - WALL - 2.0,
            WALL + 4.0,
            port_y,
            USBC_Z_CENTER,
            USBC_PORT_W,
            USBC_PORT_H,
        )
        boot_recess = make_pill_x(
            OUTER_W - USBC_BOOT_DEPTH,
            USBC_BOOT_DEPTH + 2.0,
            port_y,
            USBC_Z_CENTER,
            USBC_BOOT_W,
            USBC_BOOT_H,
        )
        body = body.cut(through_pill).cut(boot_recess)

    # 7. Rear bottom cable strain-relief notch (if routing cut 5-wire USB-B cable cleanly out the back)
    cable_notch = Part.makeBox(
        CABLE_NOTCH_W,
        WALL + 6.0,
        CABLE_NOTCH_H,
        Vector((OUTER_W - CABLE_NOTCH_W) / 2.0, OUTER_D - WALL - 3.0, LID_THICK - 0.5),
    )
    body = body.cut(cable_notch)

    # 8. Subtle fingernail pry relief slots on lower rear-left and rear-right seam for easy tool-less opening
    for px in (6.0, OUTER_W - 14.0):
        pry = Part.makeBox(8.0, 2.0, 1.4, Vector(px, OUTER_D - 1.2, LID_THICK - 0.2))
        body = body.cut(pry)

    # 9. Sleek rear cooling vent slots (3 horizontal slots across rear wall)
    for i in range(3):
        vz = 15.5 + i * 4.2
        vent = Part.makeBox(
            42.0,
            WALL + 6.0,
            1.6,
            Vector((OUTER_W - 42.0) / 2.0, OUTER_D - WALL - 3.0, vz),
        )
        body = body.cut(vent)

    body = body.removeSplitter()

    # Crisp exterior edge fillets (kept clear of bottom mating seam z=LID_THICK)
    try:
        fillet_edges = []
        for e in body.Edges:
            if e.Length > 12.0:
                bb = e.BoundBox
                is_bottom_edge = abs(bb.ZMin - LID_THICK) < 0.3 and abs(bb.ZMax - LID_THICK) < 0.3
                if is_bottom_edge:
                    continue
                on_left_or_right = (abs(bb.XMin) < 0.2 and abs(bb.XMax) < 0.2) or (
                    abs(bb.XMin - OUTER_W) < 0.2 and abs(bb.XMax - OUTER_W) < 0.2
                )
                on_rear_top = abs(bb.ZMin - REAR_H) < 0.5 and abs(bb.ZMax - REAR_H) < 0.5
                if on_left_or_right or on_rear_top:
                    fillet_edges.append(e)
        if fillet_edges:
            body = body.makeFillet(1.4, fillet_edges)
    except Exception as ex:
        FreeCAD.Console.PrintWarning(f"Fillet partial skip: {ex}\n")

    return body


def build_bottom_lid():
    # 1. Base plate (zero screw holes!)
    lid = Part.makeBox(OUTER_W, OUTER_D, LID_THICK, Vector(0.0, 0.0, 0.0))

    # 2. Stepped mating alignment lip (leaves clearance gaps around snap clips & rear cable notch)
    lip_inset = WALL - 1.0 + LIP_CLEAR
    lip_outer = Part.makeBox(
        OUTER_W - 2 * lip_inset,
        OUTER_D - 2 * lip_inset,
        LIP_H,
        Vector(lip_inset, lip_inset, LID_THICK - 0.2),
    )
    lip_inner = Part.makeBox(
        OUTER_W - 2 * (lip_inset + 1.5),
        OUTER_D - 2 * (lip_inset + 1.5),
        LIP_H + 1.0,
        Vector(lip_inset + 1.5, lip_inset + 1.5, LID_THICK - 0.5),
    )
    lip_frame = lip_outer.cut(lip_inner)

    # Clear alignment lip at rear cable notch & snap clip bases so clips flex freely!
    notch_clear = Part.makeBox(
        CABLE_NOTCH_W + 1.0,
        6.0,
        LIP_H + 1.2,
        Vector((OUTER_W - CABLE_NOTCH_W - 1.0) / 2.0, OUTER_D - 6.0, LID_THICK - 0.5),
    )
    lip_frame = lip_frame.cut(notch_clear)
    # Clear lip around side & rear snap clips
    lip_frame = lip_frame.cut(Part.makeBox(6.0, SNAP_W + 3.0, LIP_H + 1.2, Vector(0.0, SIDE_SNAP_Y0 - 1.5, LID_THICK - 0.5)))
    lip_frame = lip_frame.cut(Part.makeBox(6.0, SNAP_W + 3.0, LIP_H + 1.2, Vector(OUTER_W - 6.0, SIDE_SNAP_Y0 - 1.5, LID_THICK - 0.5)))
    for rx in REAR_SNAP_X:
        lip_frame = lip_frame.cut(Part.makeBox(SNAP_W + 3.0, 6.0, LIP_H + 1.2, Vector(rx - 1.5, OUTER_D - 6.0, LID_THICK - 0.5)))

    lid = lid.fuse(lip_frame)

    # 3. Four Compliant Cantilever Snap-Fit Clips (click cleanly into internal wall grooves!)
    clip_gap = 0.25  # Clearance from inner housing wall
    # Left front-side snap clip
    lx = WALL + clip_gap
    clip_l = Part.makeBox(SNAP_THICK, SNAP_W, SNAP_H + 0.2, Vector(lx, SIDE_SNAP_Y0, LID_THICK - 0.2))
    barb_l = make_snap_barb_x(SIDE_SNAP_Y0, SNAP_W, lx, SNAP_Z_BARB, SNAP_BARB, -1.0)
    # Right front-side snap clip
    rx_wall = OUTER_W - WALL - clip_gap
    clip_r = Part.makeBox(SNAP_THICK, SNAP_W, SNAP_H + 0.2, Vector(rx_wall - SNAP_THICK, SIDE_SNAP_Y0, LID_THICK - 0.2))
    barb_r = make_snap_barb_x(SIDE_SNAP_Y0, SNAP_W, rx_wall, SNAP_Z_BARB, SNAP_BARB, +1.0)
    lid = lid.fuse(clip_l).fuse(barb_l).fuse(clip_r).fuse(barb_r)

    # Two rear snap clips
    ry_wall = OUTER_D - WALL - clip_gap
    for rx in REAR_SNAP_X:
        clip_b = Part.makeBox(SNAP_W, SNAP_THICK, SNAP_H + 0.2, Vector(rx, ry_wall - SNAP_THICK, LID_THICK - 0.2))
        barb_b = make_snap_barb_y(rx, SNAP_W, ry_wall, SNAP_Z_BARB, SNAP_BARB, +1.0)
        lid = lid.fuse(clip_b).fuse(barb_b)

    # 4. Center-spine ESP32-S3 cradle pedestals (14.5mm tall, 15mm wide — sits right BETWEEN
    # the two 25.4mm-spaced YD-ESP32-S3 pin rows with >5mm clearance on BOTH sides!)
    spine_w = 15.0
    spine_y0 = ESP_Y_MID - spine_w / 2.0

    ped_left = Part.makeBox(8.0, spine_w, ESP_PIN_CLEAR_Z + 0.2, Vector(ESP_X0 + 7.0, spine_y0, LID_THICK - 0.2))
    ped_right = Part.makeBox(8.0, spine_w, ESP_PIN_CLEAR_Z + 0.2, Vector(ESP_X1 - 15.0, spine_y0, LID_THICK - 0.2))
    end_stop_l = Part.makeBox(2.4, spine_w, ESP_PIN_CLEAR_Z + 3.0, Vector(ESP_X0 - 2.4, spine_y0, LID_THICK - 0.2))
    guide_f = Part.makeBox(12.0, 2.0, ESP_PIN_CLEAR_Z + 2.4, Vector(ESP_X0 + 26.0, ESP_Y0 - 2.0, LID_THICK - 0.2))
    guide_r = Part.makeBox(12.0, 2.0, ESP_PIN_CLEAR_Z + 2.4, Vector(ESP_X0 + 26.0, ESP_Y1, LID_THICK - 0.2))

    lid = lid.fuse(ped_left).fuse(ped_right).fuse(end_stop_l).fuse(guide_f).fuse(guide_r)

    # 5. Four recessed rubber-foot pads on clean screwless underside
    foot_positions = [
        (11.0, 10.0),
        (OUTER_W - 11.0, 10.0),
        (11.0, OUTER_D - 10.0),
        (OUTER_W - 11.0, OUTER_D - 10.0),
    ]
    for fx, fy in foot_positions:
        lid = lid.cut(Part.makeCylinder(FOOT_DIA / 2.0, FOOT_DEPTH + 0.2, Vector(fx, fy, -0.1)))

    return lid.removeSplitter()


def build_reference_boards():
    return Part.makeBox(64.5, 28.0, ESP_PCB_THICK, Vector(ESP_X0 + 0.5, ESP_Y_MID - 14.0, ESP_RAIL_Z))


housing = build_housing()
bottom_lid = build_bottom_lid()
esp_ref = build_reference_boards()

assert len(housing.Solids) == 1, f"Expected 1 housing solid, got {len(housing.Solids)}"
assert len(bottom_lid.Solids) == 1, f"Expected 1 lid solid, got {len(bottom_lid.Solids)}"

inter_hl = housing.common(bottom_lid).Volume
inter_he = housing.common(esp_ref).Volume
inter_le = bottom_lid.common(esp_ref).Volume
print(f"Solids -> housing={len(housing.Solids)}, lid={len(bottom_lid.Solids)}")
print(f"Interference -> housing/lid={inter_hl:.4f}, housing/esp={inter_he:.4f}, lid/esp={inter_le:.4f} mm^3")

obj_body = doc.addObject("Part::Feature", "Enclosure_Body")
obj_body.Shape = housing

obj_lid = doc.addObject("Part::Feature", "Enclosure_Bottom_Lid")
obj_lid.Shape = bottom_lid

doc.recompute()

out_dir = r"C:\Users\Jordan\.gemini\antigravity\scratch\turntable-sendspin\cad"
os.makedirs(out_dir, exist_ok=True)

# Pre-orient housing FLAT ON ITS REAR WALL (y=OUTER_D -> z=0) so Bambu Studio prints it
# with huge bed adhesion and ZERO overhangs > 40 deg (no supports needed!).
housing_print = housing.copy()
housing_print.rotate(Vector(0, 0, 0), Vector(1, 0, 0), -90.0)
bb_p = housing_print.BoundBox
housing_print.translate(Vector(-bb_p.XMin, -bb_p.YMin, -bb_p.ZMin))
obj_body_print = doc.addObject("Part::Feature", "Enclosure_Body_PrintOrientation")
obj_body_print.Shape = housing_print
doc.recompute()

Mesh.export([obj_body_print], os.path.join(out_dir, "enclosure_body.stl"))
Mesh.export([obj_lid], os.path.join(out_dir, "enclosure_bottom.stl"))

# Also remove temp print-oriented object so the assembly STEP/FCStd stays assembled!
doc.removeObject("Enclosure_Body_PrintOrientation")
doc.recompute()

result = Part.makeCompound([housing, bottom_lid])
