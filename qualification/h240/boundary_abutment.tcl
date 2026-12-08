# Select target locations beside actual addEndCap instances using integer sites/rows.
# Unused probes stay in the reserved central staging area and create no covered contact.
proc intersects_area {a b} {
    lassign $a l d r u
    lassign $b ll dd rr uu
    return [expr {$l<$rr && $r>$ll && $d<$uu && $u>$dd}]
}
proc boundary_probes {} {
    global boundary_tests boundary_cutboxes boundary_grid placements
    lassign $boundary_grid width height tw th
    set caps {}
    foreach ptr [dbGet top.insts.name ENDCAP* -p] {
        set xy [lindex [dbGet $ptr.box] 0]
        lassign $xy x y r u
        set box [list [expr {round($x/.057)}] [expr {round($y/.240)}] [expr {round($r/.057)}] [expr {round($u/.240)}]]
        lappend caps [list [dbGet $ptr.name] [dbGet $ptr.cell.name] $box]
    }
    set busy $boundary_cutboxes
    foreach c $caps {lappend busy [lindex $c 2]}
    # Staging positions are kept free even when individual probes move.
    foreach p $placements {
        lassign $p inst x y o
        set x [expr {round($x/.057)}]; set y [expr {round($y/.240)}]
        lappend busy [list $x $y [expr {$x+$tw}] [expr {$y+$th}]]
    }
    set fp [open boundary-contacts.tsv w]
    foreach request $boundary_tests {
        lassign $request inst master side options
        set found 0
        foreach cap $caps {
            lassign $cap other key box
            if {$master ne $key} {continue}
            lassign $box l d r u
            set points {}
            switch -- $side {
                left  {for {set y [expr {$d-$th+1}]} {$y<$u} {incr y} {lappend points [list $r $y]}}
                right {for {set y [expr {$d-$th+1}]} {$y<$u} {incr y} {lappend points [list [expr {$l-$tw}] $y]}}
                above - below {
                    set y [expr {$side eq "above" ? $d-$th : $u}]
                    for {set x [expr {$l-$tw+1}]} {$x<$r} {incr x} {lappend points [list $x $y]}
                }
                corner {
                    foreach x [list $r [expr {$l-$tw}]] {
                        foreach y [list $u [expr {$d-$th}]] {lappend points [list $x $y]}
                    }
                }
            }
            foreach point $points {
                lassign $point x y
                set probe [list $x $y [expr {$x+$tw}] [expr {$y+$th}]]
                if {$x<0 || $y<0 || $x+$tw>$width || $y+$th>$height} {continue}
                set allowed {}
                foreach option $options {
                    lassign $option xp yp orient
                    if {$x%2==$xp && $y%2==$yp} {set allowed $orient; break}
                }
                if {$allowed eq {}} {continue}
                set blocked 0
                foreach rect $busy {if {[intersects_area $probe $rect]} {set blocked 1; break}}
                if {$blocked} {continue}
                placeInstance $inst [expr {$x*.057}] [expr {$y*.240}] [dict get {N R0 FN MY FS MX S R180} $allowed] -fixed
                lappend busy $probe
                puts $fp [join [list $inst $master $side $other $x $y $allowed] "\t"]
                set found 1
                break
            }
            if {$found} {break}
        }
        if {!$found} {puts $fp [join [list $inst $master $side unavailable] "\t"]}
    }
    close $fp
}
boundary_probes
