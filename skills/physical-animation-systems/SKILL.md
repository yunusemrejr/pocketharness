---
name: physical-animation-systems
description: Build physically coherent animated springs, ropes, cloth, contacts and coupled motion with stable stepping, units and numerical diagnostics. Use when physical behavior matters, not for ordinary UI easing.
---

Choose the intended fidelity: art-directed plausibility, interactive simulation, or quantitatively faithful mechanics. Keep deliberate exaggeration identifiable; do not impose conservation or realistic gravity on decorative UI motion.

- Use a fixed simulation step with bounded catch-up; interpolate presentation independently. Tune springs using explicit stiffness, damping and mass, and compare timestep refinement against an analytic or known solution.
- Measure constraint residuals, contact penetration, friction behavior and energy trends. An apparent physical fault may come from units, integrator error or timing rather than the force model.
- Use `pocket kit spring` for the native damped-spring helper; run `pocket kit` for its current arguments. Implement coupled constraints in the project's existing language and validate known limiting cases. No `scripts/physics-check.mjs` is bundled.

Record units, coordinate handedness, up axis, simulation rate and presentation rate before coupling systems. Evaluate the same physical duration at several render rates; compare solver rates separately. A smooth screenshot cannot establish stability. Choose observable tolerances such as maximum stretch, penetration, settling time or energy residual, and demonstrate only the checks relevant to the requested effect.

No collision engine is bundled. State the tested conditions and tolerances before claiming stability.
