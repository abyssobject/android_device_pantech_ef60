# overlay-static — compile-time resource overlays

Listed in `DEVICE_PACKAGE_OVERLAYS` and `PRODUCT_ENFORCE_RRO_EXCLUDED_OVERLAYS` (device.mk), so these
resources are merged into the target package when it is built instead of being turned into an RRO.
Use it only for resources an RRO cannot replace safely (layouts with ids and res-auto attributes).

## SystemUI keyguard bouncers (`res-keyguard/layout/keyguard_*_motion_layout.xml`)

Copies of the SystemUI layouts without `androidprv:layoutDescription` (the MotionLayout scene);
nothing else differs (`scripts/dev/mk_kg_overlay.sh` in the porting repository regenerates them
from the SystemUI sources and shows the diff — redo it after a SystemUI update).

Why: with the released flag `lockscreen.enable_landscape` SystemUI always inflates the MotionLayout
bouncers. While a scene is set, MotionLayout re-solves both constraint sets of the current
transition on every measure, and `MotionLayout.Model#measure` computes them twice, so one measure
of the PIN pad (a Flow of 12 keys) runs the constraint solver five times; the bouncer container
measures it twice per pass. On MSM8974 the two frames that show the PIN bouncer took 87 ms and
102 ms of measure (CPU at 2265 MHz), a visible stutter each time the bouncer appears.

The scene only adds the split (landscape on a small screen) and half-folded states. ef60 has no
postures and the keyguard does not rotate (Lineage lockscreen rotation off by default). Without
a scene MotionLayout measures and lays out exactly like a ConstraintLayout, and the calls SystemUI
makes on it (`jumpToState`, `getCurrentState`, `setMaxWidth`) do nothing scene-related. If lockscreen
rotation is turned on, the landscape bouncer is shown unsplit.
