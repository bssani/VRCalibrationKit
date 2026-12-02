using UnrealBuildTool;

public class VRCalibrationKitTarget : TargetRules
{
    public VRCalibrationKitTarget(TargetInfo Target) : base(Target)
    {
        Type = TargetType.Game;
        DefaultBuildSettings = BuildSettingsVersion.Latest;
        IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
        ExtraModuleNames.Add("VRCalibrationKit");
    }
}
