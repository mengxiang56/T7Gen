# H240/P57 SVT filler insertion, matching the N7 reference swap table.
proc insert_library_fillers {suffix} {
    set candidates {}
    foreach sites {64 32 16 12 8 4 3 2 1} {lappend candidates FILL${sites}$suffix}
    setFillerMode -avoid_abutment_patterns {1:1} -fitGap false
    setFillerMode -core $candidates -swap_cell [list [list FILL1$suffix FILL1NOBCM$suffix]]
    addFiller -doDRC false
    checkFiller
}
proc verify_library_taps {suffix} {
    set taps [list TAPCELL$suffix TAPCELLL1R2$suffix TAPCELLL2R1$suffix TAPCELLL1R1$suffix]
    verifyWellTap -cell $taps -rule 50 -avoidAbutment -siteOffset 3 -report integration-taps.rpt
}
