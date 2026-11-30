"""
Nastenna krabicka: ESP32-DevKitC (dupont kable) + modul GROW FP002 na celnej strane.
Suradnice (globalne, pri pohlade spredu):
  X doprava, Y hore (Y=0 = vnutorna spodna stena), Z do hlbky (Z=0 = vonkajsia celna plocha).
Diely: telo (shell), veko (lid, ide na stenu), drziak FP002 (clamp).
Vsetky rozmery v mm.
"""
import cadquery as cq

# ---------------- parametre ----------------
WALL = 2.4          # bocne steny
FRONT = 2.4         # hrubka celneho panelu
LID_T = 3.0         # hrubka veka
IW = 45.0           # vnutorna sirka
IH = 89.2           # vnutorna vyska
DIN = 25.0          # vnutorna hlbka (celo -> veko)
R_OUT = 4.0         # zaoblenie zvislych hran
CLR = 0.3           # vola veko/telo

# FP002 (podla vykresu)
FP_HOLE = 32.4      # otvor v cele (Ø32 + vola)
FP_BODY_R = 16.0
FP_BODY_L = 9.0     # telo za prirubou
FP_FLANGE_R = 18.0
FP_FLANGE_T = 2.0
FP_SCREW_DX = 25.65 / 2   # M3 otvory
FP_CONN_W, FP_CONN_H, FP_CONN_L = 7.0, 14.0, 5.0
FP_YC = 70.2        # stred modulu (vnutorne Y)

# ESP32-DevKitC V4
PCB_W, PCB_L, PCB_T = 27.9, 52.0, 1.6
PCB_Y0 = 1.2                    # spodny okraj dosky (koniec s USB-C, pri spodnej stene)
PCB_Y1 = PCB_Y0 + PCB_L         # horny okraj (antena, k FP002)
CLAMP_LEG_EXTRA = 5.0           # predlzenie opornych stien drziaka FP002
USBC_W, USBC_H = 13.0, 7.5      # otvor pre USB-C konektor kabla
BOT_TAB_X = 17.5                # spodne jazycky mimo radov pinov
ROW_X = 25.4 / 2                # rady pinov
H_RAIL = 19.7                   # vyska podpery = 2.5 plast + 14 dupont + 3.2 ohyb
MOD_T = 3.1                     # WROOM-32 hrubka
USB_T = 3.2                     # USB-C

Z_L = FRONT + DIN               # vnutorna plocha veka
Z_PCB_BOT = Z_L - H_RAIL
Z_PCB_TOP = Z_PCB_BOT - PCB_T   # smerom k celu (mensie Z)

OW = IW + 2 * WALL
OY0, OY1 = -WALL, IH + WALL
OH = OY1 - OY0
OCY = (OY0 + OY1) / 2


def box(x0, x1, y0, y1, z0, z1):
    return (cq.Workplane("XY")
            .box(x1 - x0, y1 - y0, z1 - z0, centered=False)
            .translate((x0, y0, z0)))


def cyl_z(x, y, r, z0, z1):
    return cq.Workplane("XY").workplane(offset=z0).center(x, y).circle(r).extrude(z1 - z0)


def cyl_y(x, z, r, y0, y1):
    return (cq.Workplane("XZ").workplane(offset=-y0).center(x, z)
            .circle(r).extrude(-(y1 - y0)))


# ---------------- TELO ----------------
def make_shell():
    outer = (cq.Workplane("XY").center(0, OCY).rect(OW, OH).extrude(Z_L)
             .edges("|Z").fillet(R_OUT)
             .faces("<Z").edges().fillet(1.2))
    inner = (cq.Workplane("XY").workplane(offset=FRONT).center(0, IH / 2)
             .rect(IW, IH).extrude(DIN + 1).edges("|Z").fillet(1.0))
    s = outer.cut(inner)
    # otvor pre FP002
    s = s.cut(cyl_z(0, FP_YC, FP_HOLE / 2, -1, FRONT + 1))
    # skrutky veka (zhora a zdola, M3 vodorovne)
    for x in (-BOT_TAB_X, BOT_TAB_X):
        s = s.cut(cyl_y(x, Z_L - 4.5, 1.7, OY0 - 1, 1))
        s = s.cut(cyl_y(x, Z_L - 4.5, 3.2, OY0 - 1, OY0 + 0.8))   # zahlbenie hlavy
    for x in (-12, 12):
        s = s.cut(cyl_y(x, Z_L - 4.5, 1.7, IH - 1, OY1 + 1))
        s = s.cut(cyl_y(x, Z_L - 4.5, 3.2, OY1 - 0.8, OY1 + 1))
    # otvor pre USB-C v spodnej stene, stredom na konektore ESP32 (otvoreny k celu)
    zc = Z_PCB_TOP - USB_T / 2
    usb = (cq.Workplane("XZ").workplane(offset=-(OY0 - 1)).center(0, zc)
           .rect(USBC_W, USBC_H).extrude(-(1 + WALL)).edges("|Y").fillet(2.5))
    s = s.cut(usb)
    s = s.cut(box(-USBC_W / 2, USBC_W / 2, OY0 - 1, 0.0, -1, zc))
    return s


# ---------------- VEKO ----------------
def make_lid():
    plate = (cq.Workplane("XY").workplane(offset=Z_L).center(0, OCY)
             .rect(OW, OH).extrude(LID_T).edges("|Z").fillet(R_OUT))
    # centrovaci lem
    lo_w, lo_h = IW - 2 * CLR, IH - 2 * CLR
    lip = (cq.Workplane("XY").workplane(offset=Z_L - 2).center(0, IH / 2)
           .rect(lo_w, lo_h).extrude(2.05)
           .cut(cq.Workplane("XY").workplane(offset=Z_L - 2.1).center(0, IH / 2)
                .rect(lo_w - 3, lo_h - 3).extrude(2.3)))
    lid = plate.union(lip)

    # jazycky so skrutkou (zhora/zdola)
    for x in (-BOT_TAB_X, BOT_TAB_X):
        lid = lid.union(box(x - 2.5, x + 2.5, CLR, CLR + 6, Z_L - 8, Z_L + 0.1))
    for x in (-12, 12):
        lid = lid.union(box(x - 4, x + 4, IH - CLR - 6, IH - CLR, Z_L - 8, Z_L + 0.1))
    # podpery ESP32 (medzi radmi pinov) + priecky
    ry0, ry1 = PCB_Y0 + 4, PCB_Y1 - 4
    for xc in (-7, 7):
        lid = lid.union(box(xc - 1.25, xc + 1.25, ry0, ry1, Z_PCB_BOT, Z_L + 0.1))
    for yc in (ry0 + 1, (ry0 + ry1) / 2, ry1 - 1):
        lid = lid.union(box(-6, 6, yc - 1, yc + 1, Z_PCB_BOT + 2, Z_L + 0.1))
    # rohove L stlpiky (poloha dosky)
    g, t, leg = 0.4, 2.0, 4.5
    zt = Z_PCB_TOP - 1.5
    xe = PCB_W / 2 + g
    for sx in (-1, 1):
        for end in ("bot", "top"):
            if end == "bot":
                # koniec s USB-C opiera stena, tu len bocne vedenie mimo jazyckov
                xa2, xb2 = sorted((sx * xe, sx * (xe + t)))
                lid = lid.union(box(xa2, xb2, 9.0, 14.0, zt, Z_L + 0.1))
                continue
            else:
                ya, yb = PCB_Y1 + g, PCB_Y1 + g + t
                sa, sb = PCB_Y1 - 1.5, PCB_Y1 + g + t
            x_in, x_out = xe - leg, xe + t
            xa, xb = sorted((sx * x_in, sx * x_out))
            lid = lid.union(box(xa, xb, ya, yb, zt, Z_L + 0.1))
            xa2, xb2 = sorted((sx * xe, sx * (xe + t)))
            lid = lid.union(box(xa2, xb2, sa, sb, zt, Z_L + 0.1))

    # diery pre skrutky do jazyckov (samorezne M3 -> Ø2.6)
    for x in (-BOT_TAB_X, BOT_TAB_X):
        lid = lid.cut(cyl_y(x, Z_L - 4.5, 1.3, -1, 10))
    for x in (-12, 12):
        lid = lid.cut(cyl_y(x, Z_L - 4.5, 1.3, IH - 10, IH + 1))
    # montazne diery na stenu: Ø4.5, zahlbenie 90° z vnutornej strany
    for y in (5.0, IH - 8.0):
        lid = lid.cut(cyl_z(0, y, 2.25, Z_L - 30, Z_L + LID_T + 1))
        cone = cq.Solid.makeCone(4.5, 0.0, 4.5, cq.Vector(0, y, Z_L - 0.01), cq.Vector(0, 0, 1))
        lid = lid.cut(cq.Workplane().add(cone))
        # uvolni podpery nad hlavou skrutky
        lid = lid.cut(cyl_z(0, y, 4.6, Z_L - 30, Z_L))
    return lid


# ---------------- DRZIAK FP002 ----------------
Z_BACK = FP_BODY_L                  # zadna plocha modulu
Z_PAD = Z_BACK + 0.3                # vola pred dotiahnutim
Z_PLATE0 = Z_PAD + 1.0 + CLAMP_LEG_EXTRA
Z_PLATE1 = Z_PLATE0 + 3.0


def make_clamp():
    hw, hh = 20.5, 10.5
    c = box(-hw, hw, FP_YC - hh, FP_YC + hh, Z_PLATE0, Z_PLATE1)
    c = c.edges("|Z").fillet(2.0)
    for sx in (-1, 1):
        xa, xb = sorted((sx * 17.0, sx * hw))
        c = c.union(box(xa, xb, FP_YC - hh, FP_YC + hh, FRONT, Z_PLATE0 + 0.1))
        c = c.union(cyl_z(sx * FP_SCREW_DX, FP_YC, 3.5, Z_PLATE0 - 1.0, Z_PLATE0 + 0.1))
        c = c.cut(cyl_z(sx * FP_SCREW_DX, FP_YC, 1.7, 0, 30))
        for sy in (-1, 1):
            c = c.cut(cyl_z(sx * 10.7, FP_YC + sy * 8.6, 2.5, 0, 30))
    c = c.cut(box(-4.5, 4.5, FP_YC - 8, FP_YC + 8, 0, 30))
    return c


# ---------------- nahradne modely na kontrolu ----------------
def dummy_fp002():
    d = cyl_z(0, FP_YC, FP_FLANGE_R, -FP_FLANGE_T, 0)
    d = d.union(cyl_z(0, FP_YC, FP_BODY_R, 0, FP_BODY_L))
    d = d.union(box(-FP_CONN_W / 2, FP_CONN_W / 2, FP_YC - FP_CONN_H / 2, FP_YC + FP_CONN_H / 2,
                    FP_BODY_L, FP_BODY_L + FP_CONN_L))
    d = d.union(box(-4, 4, FP_YC - 7, FP_YC + 7, FP_BODY_L + FP_CONN_L, Z_L - 1))   # konektor kabla
    return d


def dummy_esp32():
    hx = PCB_W / 2
    d = box(-hx, hx, PCB_Y0, PCB_Y1, Z_PCB_TOP, Z_PCB_BOT)
    d = d.union(box(-9, 9, PCB_Y1 - 25.5, PCB_Y1 + 0.5, Z_PCB_TOP - MOD_T, Z_PCB_TOP))   # WROOM
    d = d.union(box(-4.5, 4.5, PCB_Y0 - 0.8, PCB_Y0 + 6.5, Z_PCB_TOP - USB_T, Z_PCB_TOP)) # USB-C
    hl = 19 * 2.54
    hy0 = (PCB_Y0 + PCB_Y1) / 2 - hl / 2
    for sx in (-1, 1):
        x = sx * ROW_X
        d = d.union(box(x - 1.27, x + 1.27, hy0, hy0 + hl, Z_PCB_BOT, Z_PCB_BOT + 2.5))   # listy
        d = d.union(box(x - 1.3, x + 1.3, hy0, hy0 + hl, Z_PCB_BOT + 2.5, Z_PCB_BOT + 16.5))  # dupont
    return d


if __name__ == "__main__":
    import os
    out = os.path.dirname(os.path.abspath(__file__))
    parts = {"telo": make_shell(), "veko": make_lid(), "drziak_fp002": make_clamp()}
    for n, p in parts.items():
        cq.exporters.export(p, f"{out}/_asm_{n}.step")
    cq.exporters.export(dummy_fp002(), f"{out}/_dummy_fp002.step")
    cq.exporters.export(dummy_esp32(), f"{out}/_dummy_esp32.step")
    print("ok")
