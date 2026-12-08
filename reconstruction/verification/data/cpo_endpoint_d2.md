# Printed CPO endpoint fixture

The TSV contains unmerged GDS rectangles on PO (17/0), CPO (17/11), MP (84/2) and PODE (206/28) from the previously signed 1254 nm D2 candidate. Coordinates use the original 0.5 nm DBU. The source GDS has SHA-256 4cf598fd86e7f49821d4a25ada1889453e9b4c721f716117addf77213740dcf7. G records are PMOS flag, row, left diffusion column and gate owner, from placement 40-60131ff5d248bd7 and the official CDL. Only the unit test reads this fixture.

The two lateral CPO runs on the internal rail end at PO axes 285 and 2223 DBU. Each has one printed MP on each side of the cut. Both risk ends survive placing a standard FILL64 at the corresponding boundary. The production check uses the emitted gate geometry, electrically identified devices, row phase and printed contact options.
