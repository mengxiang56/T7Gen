# Small H240 integration sample using the M0-M2 portion of the PDK power plan.
foreach net {VDD VSS} {globalNetConnect $net -type pgpin -pin $net -inst *}
setSrouteMode -connectBrokenCorePin 1
lassign [lindex [dbGet top.fplan.coreBox] 0] llx lly urx ury
sroute -nets {VSS VDD} -connect corePin -corePinTarget none -allowJogging 0 \
    -allowLayerChange 0 -corePinLayer M0 -corePinWidth 0.060 \
    -area [list $llx [expr {$lly+.120}] $urx [expr {$ury-.120}]]
foreach {layer bottom direction rule pitch separation starts} {
    M1 M0 vertical VIAGEN01_RECT 20.520 0.057 {VDD 3.648 VSS 1.938}
    M2 M1 horizontal VIAGEN12 20.160 0.120 {VSS 0.180 VDD 0.660}
} {
    set width [dbGet [dbGet head.layers.name $layer -p].width]
    setViaGenMode -reset
    setViaGenMode -use_CCE 1
    setViaGenMode -use_fgc 1
    setAddStripeMode -stacked_via_bottom_layer $bottom -stacked_via_top_layer $layer
    setViaGenMode -viarule_preference $rule
    foreach {net center} $starts {
        set vertical [expr {$direction eq "vertical"}]
        set origin [expr {$vertical ? $llx : $lly}]
        set stop [expr {$vertical ? $urx-.171 : $ury+.120}]
        addStripe -layer $layer -direction $direction -nets [list $net $net] \
            -width $width -set_to_set_distance $pitch -spacing [expr {$separation-$width}] \
            -start [expr {$origin+$center-$width/2}] -stop $stop
    }
}
colorizeGeometry
streamOut pg-only.gds -mapFile $map -units 2000 -mode ALL -merge leaves.gds
defOut -routing pg-special.def
verifyConnectivity -type special -nets {VDD VSS} -report pg-special.rpt
