if {[file exists frozen-placement.def]} {
    source qualification.tcl
    defIn frozen-placement.def
    if {[info exists library_integration] && $library_integration} {
        insert_library_fillers $suffix
        verify_library_taps $suffix
    }
    checkPlace placement.rpt
    require_clean_placement placement.rpt
    defOut fixture.def
    set map [lindex [glob $kit/rules/techfiles/PRTF_Innovus*/PR_tech/Cadence/GdsOutMap/*9M_1X_h_1Xa_v_1Ya_h_4Y_vhvh_1R*.map] 0]
    streamOut placed.gds -mapFile $map -units 2000 -mode ALL -merge leaves.gds
    source route_fixture.tcl
    exit
}
