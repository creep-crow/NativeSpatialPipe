# Listener wireframe model

Geometry source: `toilet-wire.js` generates the geometric acoustic listener glyph procedurally via `buildListenerGlyph()` — an orientation ring, inner center marker, and forward directional chevron pointing along `-Z` (listener front) — without external 3D model files or a glTF runtime.

`toilet-wire.js` exports `listenerLines`, `listenerFaces`, `listenerConeFaces`, and `listenerCore` for the visualization frontend, along with compatibility aliases `toiletLines` and `toiletFaces` used by existing offline tests.

The original bottom of the wireframe is y=-0.8 of the reference grid. The front end is moved up by 0.20 screen units by default, and the bottom is displayed at y=-0.60; the height saved by the old version of the slider will continue to be read; the slider will no longer be displayed on the interface. The seated head (listener coordinates) is always the origin y=0. These are relative scales within the frame and do not claim that Wwise object coordinates have metric calibration. The interface does not display additional listener text labels.

The current perspective can be saved by "Set Current as Default", and the saved horizontal angle, pitch angle, zoom and toilet height will be restored when resetting. The toilet only visually follows credible relative flow and steering candidates within a few degrees and rotates around the center of the outer frame of the wire frame; it does not represent the measured six-degree-of-freedom posture of the monitor.

Viewing angle switching provides oblique, front, top and left sides. Front is defined according to the direction of the listener: looking from behind the toilet toward the front of the sound field. The oblique side uses the reset perspective saved by the machine; the front, top, and left sides are automatically scaled according to the projection range of the current object and the toilet line frame. The horizontal dragging and vertical dragging of the mouse have been reversed compared to the old version.

The toilet wireframe uses the screen projection of the original 230 patches to determine occlusion: the edges covered by closer patches are still drawn, but the transparency is reduced from 0.46 to 0.075. Occlusion is updated at about 20 Hz, and the wireframe maintains the original frame rate; it is recalculated immediately when switching perspectives. Only the visual lines are modified here and telemetry and heading estimation are not affected.
