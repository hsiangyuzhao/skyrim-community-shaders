# extract.pl <source tree> <output directory>: the scene's own functions and types, word for word, for test.cpp.
use strict; use warnings; my ($t, $o) = @ARGV;
sub slurp { local $/; open my $f, "<:raw", $_[0] or die "$_[0]: $!"; my $s = <$f>; $s =~ s/\r\n/\n/g; $s }
sub put { open my $f, ">:raw", "$o/$_[0]" or die; print $f $_[1] }
my $cpp = slurp("$t/src/Features/RayTracing/Scene.cpp"); my $h = slurp("$t/src/Features/RayTracing/Scene.h"); my $rt = slurp("$t/src/Features/RayTracing.cpp");
my $fix = slurp("$t/src/EngineFixes/UpstreamEngineFixes.cpp");
# a member function: from its first line to the closing brace at the same indent
sub fn { my ($n, $optional) = @_; $cpp =~ /^(\t(?:[\w:<>&\*\[\] ,]+ )?\*?Scene::\Q$n\E\([^;{]*?\n?[^;{]*?\n\t\{\n.*?^\t\}\n)/ms or do { return "" if $optional; die "no Scene::$n" }; $1 }
sub range { my ($s, $a, $b) = @_; my $i = index $s, $a; my $j = index $s, $b, $i; die "no range $a" if $i < 0 || $j < 0; substr $s, $i, $j - $i }
my ($statics) = $h =~ /(\t\t\/\/ Statics with instances of their own[^\n]*\n.*?)\t\};\n\}/s or die "no ownStatics_";
my $clock = $h =~ /(\t\tstruct WindClock\n.*?windShareK_, windShareRate_;\n)/s ? "$1" : "";
# what a newer scene has beside these: every line of the header between the marks "(stage)" and "(end of stage)"
my $stage = $h =~ /\t\t\/\/ \(stage\)[^\n]*\n(.*?)\t\t\/\/ \(end of stage\)/s ? "$1" : "";
put("types.inl", range($h, "\tstruct SkipCounts\n", "\tclass Scene\n"));
put("cell.inl", range($h, "\t\t/// A hidden node a walk met, and whose 3D it is in.\n", "\t\tvoid Release(RayTracingRT::Backend& a_backend, Cell& a_cell);\n")
	. range($h, "\t\tstruct ObjectRef\n", $stage ? "\t\t// (stage)" : "\t\tvoid UpdateObjects(") . range($h, "\t\tstruct TrackedEntry\n", "\t\tvoid IndexGeometry(")
	. range($h, "\t\tstruct WindInstance\n", "\t\t// (S1.1a) Its plain state is SceneCore's ShapeState")
	. range($h, "\t\tstruct HandOffCounts\n", "\t\t/// Every ready item is handed off now")
	. join("", map { $h =~ /(\t\tstatic constexpr [\w:]+ $_ = [^\n]*\n)/ ? "$1" : die "no $_" } qw(kWindNewSourcesPerFrame kWindNewSourcesTransition kWindNewInstancesPerFrame kWindNewInstancesTransition
		kWindMaxRadius kWindRadiusMargin kWindReleaseScale))
	. "$statics$clock$stage");
my $constants = join "", map { $cpp =~ /(\t\tconstexpr std::(?:size_t|uint32_t) $_ = [^\n]*\n)/ ? "$1" : "" } qw(kValidatePerFrame kSettleFrames kRecaptureFrames);
put("functions.inl", "namespace\n{\n$constants}\n" . join("\n",
	(map { fn($_) } qw(Unhidden CaptureRef UpdateWind VisitWind Settle SettleAll SettleBaked Gather Update CapturedCellOf GetInteriorBounds GetInteriorRect GetLoadedRect Validate UpdateWindPoses
		CaptureResumable CaptureLeaf Meet Leave Forget CaptureObjectRef CollectInstances AppendObjectInstances AppendShapeInstance HandOff HeldCounts EndFrame Bury)),
	map { fn($_, 1) } qw(Capture GiveUp NearestToCapture CheckRefs ComesAndGoes UpdateObjects TakeOver CountStatics UpdateWindSharedRate CaptureShapes TakeArrivals TakeCellRefs SettleObjects Built ShapeReady Track Relievable LeaveStage SettleCell Relieve ReleaseLeaving)));
# When does the frame-start step run indoors, and is there an engine fix that keeps the trees moving on long frames?
$rt =~ /const bool earlyIndoors = ([^;]+);/ or die "no earlyIndoors"; (my $early = $1) =~ s/interior && InteriorWanted\(\) && //;
my $level = $h !~ /StaticMerge\.h/ ? 0 : $stage eq "" ? 1 : $h !~ /a_memoryUsed/ ? 2 : 3;
# The gate asks where the player is (else only whether they arrived); a loading screen with no word of it is made up for on the first world frame.
my $gate = $h =~ /RayTracingArrival::Place place_/ ? 1 : 0; my $after = $rt =~ /^\tPrepareAfterLoading\(\);/m ? 1 : 0;
# The rules of merging, with the number of late statics that is worth it as a variable: the plays ask of the mechanics with it at 1, of the rule with it as it is.
if ($level) { my $m = slurp("$t/src/Features/RayTracing/StaticMerge.h"); $m =~ s/^#pragma once\n//; $m =~ s/inline constexpr (std::uint32_t kApartStatics = \d+;)/inline $1/ or die "no kApartStatics"; put("merge.inl", $m) }
put("frame.inl", "#define PLACE $gate\n#define AFTER_LOADING $after\n#define EARLY_INDOORS(scene, interiorRect) ($early)\n#define TREES_ON_LONG_FRAMES " . ($fix =~ /void InstallTreeUpdate\(\)/ ? 1 : 0) . "\n#define LEVEL $level  // 0: no merging, 1: bd54b98f0, 2: one stage, 3: captures anew come last and give way\n");
