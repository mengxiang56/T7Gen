# Source before init_design; keep the original technology and PAR edge table.
namespace eval mgen_h240 {
    variable base [file normalize [file dirname [info script]]]
    variable suffix BWP240H8P57PDSVT
    variable stream_library [file join $base views leaves.gds]
}
source [file join $mgen_h240::base policy library_integration.tcl]
proc mgen_h240::lef_files {tech par} {
    variable base
    set files [list $tech $par [file join $base views cell-library.lef]]
    foreach f $files {if {![file readable $f]} {error "Cannot read physical library $f"}}
    return $files
}
proc mgen_h240::insert_taps {} {
    variable suffix
    addWellTap -cell TAPCELL$suffix -cellInterval 9.120 -checkerBoard -avoidAbutment -siteOffset 3
}
# Reserve a reviewed two-site slot in microns before automatic filler insertion.
proc mgen_h240::reserve_guard {name x y orient} {
    variable suffix
    addInst -cell FILL2$suffix -inst $name -physical
    placeInstance $name $x $y $orient -fixed
}
proc mgen_h240::insert_fillers {} {
    variable suffix
    insert_library_fillers $suffix
}
proc mgen_h240::check_placement {} {
    variable suffix
    checkPlace mgen-placement.rpt
    set fp [open mgen-placement.rpt]
    set txt [read $fp]
    close $fp
    if {![regexp {## No violations found ##} $txt] || ![regexp {Number of Unplaced Instances = 0\M} $txt]} {
        error "H240 checkPlace failed; see mgen-placement.rpt"
    }
    redirect -variable report {checkFiller}
    if {![regexp {Total number of gaps found:\s*0\M} $report]} {error "H240 checkFiller failed: $report"}
    verify_library_taps $suffix
    set fp [open integration-taps.rpt]
    set txt [read $fp]
    close $fp
    if {![regexp {Found 0 violations in total} $txt]} {error "See integration-taps.rpt"}
    defOut mgen-placed.def
    # The geometry check runs on the integration host before configuring fill.
}
proc mgen_h240::select_taps {} {
    variable suffix
    set taps [list TAPCELL$suffix TAPCELLL1R2$suffix TAPCELLL2R1$suffix TAPCELLL1R1$suffix]
    swap_well_taps -cells $taps -default_cell TAPCELL$suffix -diffusion_forbidden_spacing 0.277 \
        -violation_report mgen-tap-selection.rpt -swap_report mgen-tap-swaps.rpt
}
