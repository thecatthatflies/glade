"""Stock Unity 2018.4 ParticleSystem layout walker (used to find Moon's changes and convert)."""
import struct


class Bad(Exception):
    pass


class R:
    def __init__(self, b, trace=False):
        self.b, self.p, self.trace = b, 0, trace

    def u8(self): v = self.b[self.p]; self.p += 1; return v
    def u16(self): v = struct.unpack_from("<H", self.b, self.p)[0]; self.p += 2; return v
    def i32(self): v = struct.unpack_from("<i", self.b, self.p)[0]; self.p += 4; return v
    def f32(self): v = struct.unpack_from("<f", self.b, self.p)[0]; self.p += 4; return v
    def align(self): self.p = (self.p + 3) & ~3
    def skip(self, n): self.p += n

    def boolean(self, name):
        v = self.u8()
        if v > 1:
            raise Bad(f"{name}: bool {v} at {self.p - 1}")
        return v

    def count(self, name, lim=100000):
        n = self.i32()
        if not 0 <= n <= lim:
            raise Bad(f"{name}: count {n} at {self.p - 4}")
        return n

    def pptr(self): self.skip(12)

    def anim_curve(self, name):
        n = self.count(name + ".m_Curve", 10000)
        self.skip(28 * n)
        pre, post, rot = self.i32(), self.i32(), self.i32()
        if not (0 <= pre <= 8 and 0 <= post <= 8 and 0 <= rot <= 8):
            raise Bad(f"{name}: infinity/rotation {pre},{post},{rot} at {self.p - 12}")

    def mmc(self, name):
        st = self.u16(); self.align()
        if st > 3:
            raise Bad(f"{name}: minMaxState {st} at {self.p - 4}")
        self.f32(); self.f32()
        self.anim_curve(name + ".maxCurve"); self.anim_curve(name + ".minCurve")

    def gradient(self, name):
        self.skip(128 + 32)
        mode = self.i32(); nc = self.u8(); na = self.u8(); self.align()
        if not (0 <= mode <= 2 and nc <= 8 and na <= 8):
            raise Bad(f"{name}: gradient mode {mode} keys {nc}/{na} at {self.p - 8}")

    def mmg(self, name):
        st = self.u16(); self.align()
        if st > 4:
            raise Bad(f"{name}: minMaxState {st} at {self.p - 4}")
        self.skip(32)
        self.gradient(name + ".max"); self.gradient(name + ".min")

    def module(self, name):
        if self.trace:
            print(f"  {self.p:6d} {name}")
        v = self.boolean(name + ".enabled"); self.align()
        return v


def multimode(r, n):
    r.f32(); r.i32(); r.f32(); r.mmc(n + ".speed")


def walk(b, trace=False, moon=True, marks=None):
    """Walk a ParticleSystem payload; returns the end offset. moon=True: Wisps' layout, where a
    disabled TrailModule/CustomDataModule is written as just its enabled flag. marks (dict) gets
    the offset right after each of those modules' enabled flag and whether it was enabled."""
    r = R(b, trace)
    r.pptr()                                       # m_GameObject
    r.f32(); r.f32(); r.i32(); r.i32(); r.i32(); r.skip(8)
    for n in ("looping", "prewarm", "playOnAwake", "useUnscaledTime", "autoRandomSeed", "useRigidbodyForVelocity"):
        r.boolean(n)
    r.align(); r.mmc("startDelay"); r.i32(); r.pptr(); r.i32(); r.i32()
    r.module("InitialModule")
    for n in ("startLifetime", "startSpeed"):
        r.mmc(n)
    r.mmg("startColor")
    for n in ("startSize", "startSizeY", "startSizeZ", "startRotationX", "startRotationY", "startRotation"):
        r.mmc(n)
    r.f32(); r.i32(); r.boolean("size3D"); r.boolean("rotation3D"); r.align(); r.mmc("gravityModifier")
    r.module("ShapeModule")
    r.i32(); r.f32(); r.f32(); r.skip(12); r.f32(); r.f32(); r.skip(36); r.i32(); r.i32(); r.f32()
    r.i32(); r.f32(); r.mmc("m_MeshSpawn.speed")     # m_MeshSpawn: mode, spread, speed (no value)
    for _ in range(5):
        r.pptr()
    r.boolean("m_UseMeshMaterialIndex"); r.boolean("m_UseMeshColors"); r.boolean("alignToDirection"); r.align()
    r.pptr(); r.i32(); r.f32(); r.i32()
    r.boolean("tcap"); r.boolean("taap"); r.boolean("tbf"); r.align()
    r.f32(); r.f32(); r.f32()
    multimode(r, "radius"); multimode(r, "arc")
    r.module("EmissionModule")
    r.mmc("rateOverTime"); r.mmc("rateOverDistance"); r.i32()
    for _ in range(r.count("m_Bursts", 1000)):
        r.f32(); r.mmc("countCurve"); r.i32(); r.f32(); r.f32()
    r.module("SizeModule")
    r.mmc("curve"); r.mmc("y"); r.mmc("z"); r.boolean("separateAxes"); r.align()
    r.module("RotationModule")
    r.mmc("x"); r.mmc("y"); r.mmc("curve"); r.boolean("separateAxes"); r.align()
    r.module("ColorModule"); r.mmg("gradient")
    r.module("UVModule")
    r.i32(); r.i32(); r.f32(); r.mmc("frameOverTime"); r.mmc("startFrame"); r.skip(8)
    r.i32(); r.i32(); r.i32(); r.i32(); r.f32(); r.i32(); r.boolean("randomRow"); r.align()
    r.skip(12 * r.count("sprites", 10000)); r.f32(); r.f32()
    r.module("VelocityModule")
    for n in ("x", "y", "z", "orbitalX", "orbitalY", "orbitalZ", "orbitalOffsetX", "orbitalOffsetY", "orbitalOffsetZ", "radial", "speedModifier"):
        r.mmc(n)
    r.boolean("inWorldSpace"); r.align()
    r.module("InheritVelocityModule"); r.i32(); r.mmc("m_Curve")
    r.module("ForceModule")
    r.mmc("x"); r.mmc("y"); r.mmc("z"); r.boolean("inWorldSpace"); r.boolean("randomizePerFrame"); r.align()
    r.module("ExternalForcesModule")
    r.f32(); r.i32(); r.i32(); r.skip(12 * r.count("influenceList", 1000))
    r.module("ClampVelocityModule")
    r.mmc("x"); r.mmc("y"); r.mmc("z"); r.mmc("magnitude")
    for n in ("separateAxis", "inWorldSpace", "mdps", "mdpv"):
        r.boolean(n)
    r.align(); r.f32(); r.mmc("drag")
    r.module("NoiseModule")
    r.mmc("strength"); r.mmc("strengthY"); r.mmc("strengthZ"); r.boolean("separateAxes"); r.align()
    r.f32(); r.boolean("damping"); r.align(); r.i32(); r.f32(); r.f32(); r.i32()
    r.mmc("scrollSpeed"); r.mmc("remap"); r.mmc("remapY"); r.mmc("remapZ"); r.boolean("remapEnabled"); r.align()
    r.mmc("positionAmount"); r.mmc("rotationAmount"); r.mmc("sizeAmount")
    r.module("SizeBySpeedModule")
    r.mmc("curve"); r.mmc("y"); r.mmc("z"); r.skip(8); r.boolean("separateAxes"); r.align()
    r.module("RotationBySpeedModule")
    r.mmc("x"); r.mmc("y"); r.mmc("curve"); r.boolean("separateAxes"); r.align(); r.skip(8)
    r.module("ColorBySpeedModule"); r.mmg("gradient"); r.skip(8)
    r.module("CollisionModule")
    r.i32(); r.i32(); r.f32(); r.boolean("a"); r.boolean("b"); r.boolean("c"); r.align()
    for _ in range(6):
        r.pptr()
    r.mmc("m_Dampen"); r.mmc("m_Bounce"); r.mmc("m_EnergyLossOnCollision")
    r.f32(); r.f32(); r.f32(); r.i32(); r.i32(); r.i32(); r.f32()
    r.boolean("collisionMessages"); r.boolean("collidesWithDynamic"); r.boolean("interiorCollisions"); r.align()
    r.module("TriggerModule")
    for _ in range(6):
        r.pptr()
    r.i32(); r.i32(); r.i32(); r.i32(); r.f32()
    r.module("SubModule")
    for _ in range(r.count("subEmitters", 100)):
        r.pptr(); r.i32(); r.i32(); r.f32()
    r.module("LightsModule")
    r.f32(); r.pptr()
    for n in ("randomDistribution", "color", "range", "intensity"):
        r.boolean(n)
    r.align(); r.mmc("rangeCurve"); r.mmc("intensityCurve"); r.i32()
    en = r.module("TrailModule")
    if marks is not None:
        marks["TrailModule"] = (r.p, en)
    if moon and not en:
        return custom_data(r, moon, marks, trace)
    r.i32(); r.f32(); r.mmc("lifetime"); r.f32(); r.i32(); r.i32(); r.f32()
    for n in ("worldSpace", "dieWithParticles", "sizeAffectsWidth", "sizeAffectsLifetime", "inheritParticleColor",
              "generateLightingData", "splitSubEmitterRibbons", "attachRibbonsToTransform"):
        r.boolean(n)
    r.align(); r.mmg("colorOverLifetime"); r.mmc("widthOverTrail"); r.mmg("colorOverTrail")
    return custom_data(r, moon, marks, trace)


def custom_data(r, moon, marks, trace):
    en = r.module("CustomDataModule")
    if marks is not None:
        marks["CustomDataModule"] = (r.p, en)
    if moon and not en:
        if trace:
            print(f"  {r.p:6d} end (size {len(r.b)})")
        return r.p
    for k in range(2):
        r.i32(); r.i32(); r.mmg(f"color{k}")
        for j in range(4):
            r.mmc(f"vector{k}_{j}")
    if trace:
        print(f"  {r.p:6d} end (size {len(r.b)})")
    return r.p


# ---- conversion -------------------------------------------------------------------------
def _mmc(v):
    curve = struct.pack("<iiii", 0, 2, 2, 4)
    return struct.pack("<H2xff", 0, v, v) + curve + curve


def _gradient_white():
    keys = struct.pack("<4f", 1, 1, 1, 1) * 2 + b"\0" * 96
    times = struct.pack("<8H", 0, 65535, 0, 0, 0, 0, 0, 0)
    return keys + times + times + struct.pack("<iBB2x", 0, 2, 2)


def _mmg_white():
    white = struct.pack("<4f", 1, 1, 1, 1)
    return struct.pack("<H2x", 0) + white + white + _gradient_white() + _gradient_white()


TRAIL_DEFAULT = (struct.pack("<if", 0, 1.0) + _mmc(1.0) + struct.pack("<fiif", 0.2, 0, 1, 0.5)
                 + bytes([0, 1, 1, 0, 1, 0, 0, 0]) + _mmg_white() + _mmc(1.0) + _mmg_white())
CUSTOM_DATA_DEFAULT = (struct.pack("<ii", 0, 4) + _mmg_white() + _mmc(0.0) * 4) * 2


def convert(b):
    """Wisps ParticleSystem payload -> stock 2018.4: write default bodies for the disabled
    Trail/CustomData modules Moon's engine leaves out."""
    marks = {}
    end = walk(b, marks=marks)
    if end != len(b):
        raise ValueError(f"ParticleSystem walk ended at {end}, size {len(b)}")
    out = bytearray(b)
    for name, body in (("CustomDataModule", CUSTOM_DATA_DEFAULT), ("TrailModule", TRAIL_DEFAULT)):
        pos, enabled = marks[name]                   # later module first, so offsets stay valid
        if not enabled:
            out[pos:pos] = body
    out = bytes(out)
    if walk(out, moon=False) != len(out):
        raise ValueError("converted ParticleSystem does not walk as stock layout")
    return out
