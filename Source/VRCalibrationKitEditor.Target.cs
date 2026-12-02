using UnrealBuildTool;

public class VRCalibrationKitEditorTarget : TargetRules
{
    public VRCalibrationKitEditorTarget(TargetInfo Target) : base(Target)
    {
        Type = TargetType.Editor;
        DefaultBuildSettings = BuildSettingsVersion.Latest;
        IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
        ExtraModuleNames.Add("VRCalibrationKit");
    }
}
