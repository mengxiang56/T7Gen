# Run with the H240/P57 PAR LEF and technology LEF matching the DRC stack.
foreach option {BUILD_PLACEMENT PG_FIXTURE} {
    if {![info exists ::env(T7GEN_$option)] && [info exists ::env(STDGEN_$option)]} {
        set ::env(T7GEN_$option) $::env(STDGEN_$option)
    }
}
set kit $::env(N7_ROOT)
set lib tcbn07_bwph240l8p57pd_base_svt
set base [lindex [glob $kit/standard_cells/${lib}_120a/*/TSMCHOME/digital/Back_End/lef/*/lef] 0]
set tech [lindex [glob $kit/rules/techfiles/PRTF_Innovus*/PR_tech/Cadence/LefHeader/Standard/VHV/PRTF_Innovus_N7_9M_1X1Xa1Ya4Y1R_UTRDL_M1P57_M2P40_M3P44_M4P76_M5P76_M6P76_M7P76_M8P76_H240.13a.tlef] 0]
set suffix BWP240H8P57PDSVT
set init_lef_file [list $tech $base/${lib}_par.lef cell-library.lef]
set init_top_cell T7GEN_CONTEXT
set init_design_settop 1
set init_pwr_net VDD
set init_gnd_net VSS
set init_verilog probe.v
if {[info exists ::env(T7GEN_BUILD_PLACEMENT)]} {
    set init_verilog placement-probes.v
} elseif {[file exists integration-route.v]} {
    set init_verilog integration-route.v
}
set timing [lindex [glob $kit/standard_cells/${lib}_120a/*/TSMCHOME/digital/Front_End/timing_power_noise/ECSM/*/${lib}tt_0p75v_25c_typical_ecsm.lib*] 0]
close [open fixture.sdc w]
set fp [open fixture.mmmc w]
puts $fp "create_library_set -name libs -timing {$timing}"
puts $fp {create_rc_corner -name rc}
puts $fp {create_delay_corner -name dc -library_set libs -rc_corner rc}
puts $fp {create_constraint_mode -name cm -sdc_files fixture.sdc}
puts $fp {create_analysis_view -name av -delay_corner dc -constraint_mode cm}
puts $fp {set_analysis_view -setup av -hold av}
close $fp
set init_mmmc_file fixture.mmmc
init_design
proc require_clean_placement {path {allow_unused_probes 1}} {
    set f [open $path r]
    set report [read $f]
    close $f
    if {![regexp {## No violations found ##} $report] || ![regexp {## Summary:} $report] ||
        (!$allow_unused_probes && ![regexp {Number of Unplaced Instances = 0\M} $report]) ||
        [regexp {Total instances with placement violations: [1-9]} $report]} {
        error "Qualification placement failed. Inspect $path before routing this fixture."
    }
}
source [file join [file dirname [info script]] library_integration.tcl]
setDesignMode -process 7
source qualification.tcl
floorPlan -site core -s $core_width $core_height 0 0 0 0
# The physical leaf rails use mask 2 for VDD and mask 1 for VSS.
# At this floorplan origin the PG followpin at y=0 is VDD.
set m0_masks {2 1 2 1 2 1 2 1 2 1}
if {[info exists ::env(T7GEN_PG_FIXTURE)]} {set m0_masks {1 2 1 2 1 2 1 2 1 2}}
add_tracks -pitch_pattern {m0 offset 0.0 pitch 0.06 {pitch 0.04 repeat 3} pitch 0.06 pitch 0.06 {pitch 0.04 repeat 3} pitch 0.06} \
    -mask_pattern [concat m0 $m0_masks {m1 2 1 m2 2 1 m3 1 2}] \
    -offset {m1 vert 0.0 m2 horiz 0.02 m3 vert 0.0 m4 horiz 0.056 m5 vert 0 m6 horiz 0.056 m7 vert 0 m8 horiz 0.056 m9 vert 0}
initCoreRow
colorizeGeometry
checkFPlan -OddEvenSiteRow
if {[info exists boundary_cutboxes]} {
    foreach b $boundary_cutboxes {
        lassign $b l d r u
        cutRow -area [list [expr {$l*.057}] [expr {$d*.24}] [expr {$r*.057}] [expr {$u*.24}]]
    }
}
set rows [lsort -real -index 0 [lmap row [dbGet top.fplan.rows] {
    list [dbGet $row.box_lly] [dbGet $row.orient]
}]]
puts "T7GEN_ROWS $rows"
if {[info exists double_rows]} {
    foreach item $double_rows {
        lassign $item site x1 y1 x2 y2
        createRow -site $site -area [list $x1 $y1 $x2 $y2] -noCheck -noFlip
    }
}
placeDesign -noPrePlaceOpt
foreach item $placements {
    lassign $item inst x y orient
    placeInstance $inst $x $y [dict get {N R0 FN MY FS MX S R180} $orient] -fixed
}
setEndCapMode -useEvenOddSite none
setEndCapMode -rightEdge BOUNDARYLEFT$suffix -leftEdge BOUNDARYRIGHT$suffix \
    -leftTopCorner BOUNDARYPCORNER$suffix -leftBottomCorner BOUNDARYNCORNER$suffix \
    -topEdge [list BOUNDARYPROW2$suffix BOUNDARYPROW4$suffix BOUNDARYPROW8$suffix] \
    -bottomEdge [list BOUNDARYNROW2$suffix BOUNDARYNROW4$suffix BOUNDARYNROW8$suffix] \
    -rightTopEdge BOUNDARYPINCORNER$suffix -rightBottomEdge BOUNDARYNINCORNER$suffix
if {[info exists boundary_tests]} {
    set wall $boundary_wall
    set edge_sizes {}
    foreach size $boundary_sizes {lappend edge_sizes BOUNDARYPROW${size}$suffix}
    set bottoms {}
    foreach size $boundary_sizes {lappend bottoms BOUNDARYNROW${size}$suffix}
    setEndCapMode -rightEdge BOUNDARYLEFT${wall}$suffix -leftEdge BOUNDARYRIGHT${wall}$suffix \
        -leftTopCorner BOUNDARYPCORNER${wall}$suffix -leftBottomCorner BOUNDARYNCORNER${wall}$suffix \
        -rightTopEdge BOUNDARYPINCORNER${wall}$suffix -rightBottomEdge BOUNDARYNINCORNER${wall}$suffix \
        -topEdge $edge_sizes -bottomEdge $bottoms
}
addEndCap
if {[info exists boundary_tests]} {source ../boundary_abutment.tcl}
# Choose a denser interval
# than the 200 um normal-region reference flow to exercise physical taps.
if {[info exists integration_guards]} {
    foreach item $integration_guards {
        lassign $item inst x y orient
        addInst -cell FILL2$suffix -inst $inst -physical
        placeInstance $inst $x $y [dict get {N R0 FN MY FS MX S R180} $orient] -fixed
    }
}
set tap_blocks {}
if {[info exists require_legal_placement] && $require_legal_placement} {
    source ../tap_fixture.tcl
    set tap_blocks [prepare_test_taps $placements $suffix]
}
addWellTap -cell TAPCELL$suffix -cellInterval 9.120 -checkerBoard -avoidAbutment -siteOffset 3
foreach block $tap_blocks {deletePlaceBlockage $block}
verifyWellTap -cell TAPCELL$suffix -rule 50 -avoidAbutment -siteOffset 3
# All logic cells were placed and fixed explicitly; assert this before
# exposing the fixed test positions to the filler command.
set test_pattern "q_*"
foreach inst [dbGet top.insts.name $test_pattern -p] {
    if {[dbGet $inst.pStatus] ne "fixed"} {error "unfixed DUT: [dbGet $inst.name]"}
}
checkPlace
defOut prefill.def
# addFiller recognizes the PLACED status for logic. It does not move them;
# the DEF-to-GDS step verifies the coordinates after filler insertion.
dbSet [dbGet top.insts.name $test_pattern -p].pStatus placed
insert_library_fillers $suffix
set taps [list TAPCELL$suffix TAPCELLL1R2$suffix TAPCELLL2R1$suffix TAPCELLL1R1$suffix]
swap_well_taps -cells $taps -default_cell TAPCELL$suffix -diffusion_forbidden_spacing 0.277 \
    -violation_report tap-before.txt -swap_report swaps-before.txt -check_only
if {![info exists before_tap_selection]} {
    swap_well_taps -cells $taps -default_cell TAPCELL$suffix -diffusion_forbidden_spacing 0.277 \
        -violation_report tap-after.txt -swap_report swaps-after.txt
}
verify_library_taps $suffix
checkFiller
checkPlace placement.rpt
if {$pin_test || ([info exists require_legal_placement] && $require_legal_placement)} {require_clean_placement placement.rpt}
defOut fixture.def
if {[info exists ::env(T7GEN_BUILD_PLACEMENT)]} {exit}
set map [lindex [glob $kit/rules/techfiles/PRTF_Innovus*/PR_tech/Cadence/GdsOutMap/*9M_1X_h_1Xa_v_1Ya_h_4Y_vhvh_1R*.map] 0]
streamOut placed.gds -mapFile $map -units 2000 -mode ALL -merge leaves.gds
if {$pin_test} {source route_fixture.tcl}
exit
