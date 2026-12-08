# Reserve the two-site OD-free FILL2 flank of an L1/R1 test tap whenever
# that space is free. A requested DUT abutment takes precedence on its side.
# Temporary blockages affect only automatic welltap insertion.
proc prepare_test_taps {placements suffix} {
    set blocks {}
    set bounds [lindex [dbGet top.fplan.coreBox] 0]
    lassign $bounds cl cb cr ct
    foreach item $placements {
        lassign $item inst px py orient
        set ptr [dbGet top.insts.name $inst -p]
        set master [dbGet $ptr.cell.name]
        if {![string match TAPCELL* $master]} {continue}
        lassign [lindex [dbGet $ptr.box] 0] l b r t
        set name tap_guard_$inst
        # Keep automatically inserted taps away from the tested tap in this
        # row and the two adjoining rows, including GROUP1 top/bottom edges.
        set box [list [expr {max($cl,$l-0.342)}] [expr {max($cb,$b-0.240)}] \
                      [expr {min($cr,$r+0.342)}] [expr {min($ct,$t+0.240)}]]
        createPlaceBlockage -name $name -type hard -box $box
        lappend blocks $name
        if {![regexp {L([12])R([12])BWP} $master -> left right]} {continue}
        if {$orient in {FN S}} {lassign [list $right $left] left right}
        foreach {side code} [list left $left right $right] {
            if {$code != 1} {continue}
            set x [expr {$side eq "left" ? $l-0.114 : $r}]
            set xr [expr {$x+0.114}]
            if {$x<$cl-0.0001 || $xr>$cr+0.0001} {continue}
            set inside [list [expr {$x+0.0005}] [expr {$b+0.0005}] [expr {$xr-0.0005}] [expr {$t-0.0005}]]
            if {[llength [dbQuery -area $inside -objType inst]]} {continue}
            set guard guard_${inst}_$side
            addInst -cell FILL2$suffix -inst $guard -physical
            placeInstance $guard $x $b [dict get {N R0 FN MY FS MX S R180} $orient] -fixed
        }
    }
    return $blocks
}
