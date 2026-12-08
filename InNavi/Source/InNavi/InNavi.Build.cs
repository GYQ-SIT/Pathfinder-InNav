// Copyright Epic Games, Inc. All Rights Reserved.

using System.IO;
using UnrealBuildTool;

public class InNavi : ModuleRules
{
	public InNavi(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		// Runtime audio (see WavFileLoader.h and ANavPlayerController::PlayWavFile) reads/decodes .wav
		// files itself via FFileHelper + USoundWaveProcedural, both already covered by Engine - no
		// audio-specific module needed. (An earlier pass vendored a third-party mp3-decoding plugin
		// here, back when mp3 support was a hard requirement; removed once wav-only was confirmed
		// sufficient - see docs/deliverables.md.)
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "InputCore", "EnhancedInput", "Json", "JsonUtilities", "ProceduralMeshComponent", "UMG", "InNaviLayoutValidator" });

		// DesktopPlatform: native "open file" dialog for importing building data.
		// Slate/SlateCore: needed to get the active window handle to parent that dialog to.
		// SQLiteCore: Epic's own built-in SQLite wrapper (FSQLiteDatabase/FSQLitePreparedStatement) -
		// the second, database-backed way to load exterior buildings (see
		// ABuildingGenerator::LoadBuildingsFromDatabase), alongside the existing JSON path. Must also be
		// enabled in InNavi.uproject's Plugins list (EnabledByDefault: false upstream).
		PrivateDependencyModuleNames.AddRange(new string[] { "ApplicationCore", "Slate", "SlateCore", "SQLiteCore", "RenderCore", "ImageCore", "Navmesh", "GeometryCore", "GeometryAlgorithms" });
		if (Target.Platform == UnrealTargetPlatform.Android)
		{
			PrivateDependencyModuleNames.AddRange(new string[] { "AndroidPermission", "LocationServicesBPLibrary", "Launch" });
			// The phone's compass (the direction the arrow of the GPS dot points), see InNavi_UPL.xml.
			AdditionalPropertiesForReceipt.Add("AndroidPlugin", Path.Combine(Utils.MakePathRelativeTo(ModuleDirectory, Target.RelativeEnginePath), "InNavi_UPL.xml"));
		}

		// The native file dialog exists on desktop only (the phone app has no import or save-as).
		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PublicSystemLibraries.AddRange(new string[] { "ole32.lib", "shell32.lib", "uuid.lib" });
		}
		else if (Target.IsInPlatformGroup(UnrealPlatformGroup.Desktop))
		{
			PrivateDependencyModuleNames.Add("DesktopPlatform");
		}

		// Uncomment if you are using online features
		// PrivateDependencyModuleNames.Add("OnlineSubsystem");

		// To include OnlineSubsystemSteam, add it to the plugins section in your uproject file with the Enabled attribute set to true
	}
}
