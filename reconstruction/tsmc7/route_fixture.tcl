setPinAssignMode -pinEditInBatch true
editPin -pin [dbGet top.terms.name] -layer M3 -side TOP -spreadType RANGE -start [list 1.14 $core_height] -end [list [expr {[dbGet top.fplan.coreBox_urx]-1.14}] $core_height] -fixOverlap 1
setPinAssignMode -pinEditInBatch false
setNanoRouteMode -dbProcessNode N7
setNanoRouteMode -routeBottomRoutingLayer 2
setNanoRouteMode -routeTopRoutingLayer 6
setNanoRouteMode -routeWithViaInPin false
setNanoRouteMode -routeWithViaOnlyForStandardCellPin false
setNanoRouteMode -routeExpAdvancedPinAccess 2
setNanoRouteMode -drouteUseLefPinTaperRule true
setNanoRouteMode -drouteExpOptimizeTrimPatch true
setNanoRouteMode -routeExpWithTrimMetal "-layer 2 -mask2 {-pitch 0.24 -core_offset 0.095 -width 0.03 } -mask2 {-pitch 0.24 -core_offset 0.225 -width 0.03 } -mask1 {-pitch 0.24 -core_offset 0.015 -width 0.03 } -mask1 {-pitch 0.24 -core_offset 0.145 -width 0.03 }"
setNanoRouteMode -routeExpForbiddenTrimMetalNonStandardCell {0.050 0.170}
if {[info exists ::env(STDGEN_PG_FIXTURE)]} {source [file join [file dirname [info script]] pg_fixture.tcl]}
routeDesign
set rmcount 0
foreach mk [dbGet -e top.markers] {
  set vals {}
  foreach field {type subType userType box layer.name message} {
    if {[catch {dbGet $mk.$field} v]} {set v ""}
    lappend vals [string map [list "\n" " " "\r" " " "\t" " "] $v]
  }
  puts "STDGEN_ROUTE_MARKER\t[join $vals \t]"
  incr rmcount
}
puts "STDGEN_ROUTE_MARKERS $rmcount"

verifyConnectivity -type regular -report connectivity.rpt
defOut -routing routed.def
streamOut routed.gds -mapFile $map -units 2000 -mode ALL -merge leaves.gds
