#if WITH_DEV_AUTOMATION_TESTS && defined(WITH_OPENCV) && WITH_OPENCV

#include "VRCalMarkerTestActor.h"
#include "VRCalAlignPointComponent.h"
#include "VRCalAlignmentComponent.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "MRUtilityKitSubsystem.h"
#include "PreOpenCVHeaders.h"
#include "opencv2/aruco.hpp"
#include "PostOpenCVHeaders.h"

bool SolveVRCalMarker(const FVector2f (&Pixels)[4], double SideMm, const FVRCalCameraModel& Model,
	const FTransform& PawnWorld, FVRCalMarkerObservation& Out);
void DetectVRCalMarkers(FVRCalCameraFrame& Frame, TFunctionRef<void(int32, const FVector2f (&)[4])> Visit);

namespace
{
constexpr auto MarkerFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

FVRCalCameraFrame MarkerFrame(const FTransform& Camera = FTransform::Identity)
{
	FVRCalCameraFrame Frame;
	Frame.Size = FIntPoint(1280, 960);
	Frame.Model = {Camera, FVector2D(1000, 1000), FVector2D(633.5, 482.5)};
	Frame.Timestamp = FDateTime(2026, 11, 15);
	return Frame;
}

// CellCm = one of the six pattern cells; 1 cm draws the 60 mm marker
void DrawM1Marker(FVRCalCameraFrame& Frame, int32 Id, const FVector& Center, const FVector& Right, const FVector& Up,
	double CellCm = 1)
{
	const FVector Normal = FVector::CrossProduct(Right, Up);
	const auto& Camera = Frame.Model.Pose.GetLocation();

	cv::Mat Pattern;
	cv::aruco::getPredefinedDictionary(cv::aruco::DICT_4X4_50)->drawMarker(Id, 6, Pattern);
	if (Frame.Pixels.IsEmpty())
	{
		Frame.Pixels.Init(FColor::White, Frame.Size.X * Frame.Size.Y);
	}

	// Clip work to projected corners and a one-cell white margin
	FVector2D Min(Frame.Size.X, Frame.Size.Y);
	FVector2D Max = FVector2D::ZeroVector;
	for (double X : {-4.0, 4.0})
	{
		for (double Y : {-4.0, 4.0})
		{
			const auto Pixel = Frame.Model.Project(Center + (Right * X + Up * Y) * CellCm);
			Min.X = FMath::Min(Min.X, Pixel.X);
			Min.Y = FMath::Min(Min.Y, Pixel.Y);
			Max.X = FMath::Max(Max.X, Pixel.X);
			Max.Y = FMath::Max(Max.Y, Pixel.Y);
		}
	}
	for (int32 Y = FMath::Max(0, FMath::FloorToInt(Min.Y)); Y < FMath::Min(Frame.Size.Y, FMath::CeilToInt(Max.Y)); ++Y)
	{
		for (int32 X = FMath::Max(0, FMath::FloorToInt(Min.X)); X < FMath::Min(Frame.Size.X, FMath::CeilToInt(Max.X)); ++X)
		{
			// Integrate subpixel coverage before detection (sample around pixel centers)
			int32 BlackSamples = 0;
			for (double Dy : {-0.375, -0.125, 0.125, 0.375})
			{
				for (double Dx : {-0.375, -0.125, 0.125, 0.375})
				{
					const FVector Ray = Frame.Model.Ray(FVector2D(X + Dx, Y + Dy));
					const FVector Offset = Camera + Ray * (FVector::DotProduct(Normal, Center - Camera) /
						FVector::DotProduct(Normal, Ray)) - Center;
					const int32 Col = FMath::FloorToInt(FVector::DotProduct(Offset, Right) / CellCm + 3);
					const int32 Row = FMath::FloorToInt(3 - FVector::DotProduct(Offset, Up) / CellCm);
					if (Col >= 0 && Col < 6 && Row >= 0 && Row < 6 && Pattern.at<uint8>(Row, Col) == 0)
					{
						++BlackSamples;
					}
				}
			}
			if (BlackSamples)
			{
				const uint8 Value = static_cast<uint8>(255 - (255 * BlackSamples + 8) / 16);
				Frame.Pixels[Y * Frame.Size.X + X] = FColor(Value, Value, Value);
			}
		}
	}
}

TArray<FVector> MarkerRectangle()
{
	return {FVector(-24, -23, 50), FVector(24, -23, 50), FVector(24, 23, 50), FVector(-24, 23, 50)};
}
}

struct FMarkerFixture
{
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
	APawn* Pawn;
	AActor* Car;
	UVRCalAlignmentComponent* Settings;
	AVRCalMarkerTestActor* Probe;
	UMRUKSubsystem* Mruk = nullptr;
	bool bOriginalWorldLock = false;
	IConsoleVariable* AnchorSwitch = IConsoleManager::Get().FindConsoleVariable(TEXT("VRCal.AnchorAlignment"));
	int32 OriginalAnchor = AnchorSwitch->GetInt();
	double Now = 10;

	explicit FMarkerFixture(bool bCameraWorks = true, bool bWorldLock = false)
	{
		AnchorSwitch->Set(0, ECVF_SetByCode);
		GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
		if (bWorldLock)
		{
			auto* GameInstance = NewObject<UGameInstance>(GEngine);
			GameInstance->InitializeStandalone();
			World->SetGameInstance(GameInstance);
			Mruk = GameInstance->GetSubsystem<UMRUKSubsystem>();
			if (Mruk)
			{
				Mruk->EnableWorldLock = true;
				bOriginalWorldLock = Mruk->EnableWorldLock;
			}
		}
		Pawn = World->SpawnActor<APawn>();
		Pawn->SetRootComponent(NewObject<USceneComponent>(Pawn));
		Pawn->GetRootComponent()->RegisterComponent();

		Car = World->SpawnActor<AActor>();
		Car->SetRootComponent(NewObject<USceneComponent>(Car));
		Car->GetRootComponent()->RegisterComponent();
		Settings = NewObject<UVRCalAlignmentComponent>(Car);
		Car->AddInstanceComponent(Settings);
		Settings->RegisterComponent();
		const TArray<FVector> Points = MarkerRectangle();
		for (int32 Index = 0; Index < Points.Num(); ++Index)
		{
			auto* Point = NewObject<UVRCalAlignPointComponent>(Car);
			Car->AddInstanceComponent(Point);
			Point->Order = Index + 1;
			Point->Label = FString::Printf(TEXT("Bolt %d"), Point->Order);
			Point->SetupAttachment(Car->GetRootComponent());
			Point->RegisterComponent();
			Point->SetWorldLocation(Points[Index]);
		}
		Probe = World->SpawnActor<AVRCalMarkerTestActor>();
		Probe->Pawn = Pawn;
		Probe->bCanStart = bCameraWorks;
		Probe->bCollectTestMessages = true;
		// Single-viewpoint fixtures; multi-view capture has its own tests
		Probe->MarkerMinViewSpreadDeg = 0;
		World->InitializeActorsForPlay(FURL());
		World->GetWorldSettings()->NotifyBeginPlay();
	}

	~FMarkerFixture()
	{
		AnchorSwitch->Set(OriginalAnchor, ECVF_SetByCode);
		World->EndPlay(EEndPlayReason::Quit);
		UGameInstance* Instance = World->GetGameInstance();
		UWorld* InstanceWorld = Instance ? Instance->GetWorld() : nullptr;
		if (Instance)
		{
			Instance->Shutdown();
		}
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		if (InstanceWorld && InstanceWorld != World)
		{
			GEngine->DestroyWorldContext(InstanceWorld);
			InstanceWorld->DestroyWorld(false);
		}
	}

	void Start() { Probe->StartCapture(Now); }
	void Frame(FVRCalCameraFrame Image)
	{
		Probe->Frame = MoveTemp(Image);
		Probe->Tick(0);
	}
	void Record(int32 Id, const FVRCalMarkerObservation& Observation)
	{
		Probe->RecordObservation(Id, &Observation, false);
	}
	void Finish() { Probe->FinishCapture(Now + 1); }
	void Timeout()
	{
		Probe->CaptureStart = World->GetRealTimeSeconds() - Probe->MarkerSessionSeconds;
		Probe->Tick(0);
	}
	void Apply() { Probe->ApplyFit(); }
	void Restore() { Probe->RestorePawn(); }
	auto Fit() const { return Probe->Fit; }
	int32 Samples(int32 Id) const
	{
		const auto* Marker = Probe->Markers.Find(Id);
		return Marker ? Marker->Samples.Num() : 0;
	}
	FVector Center(int32 Id) const { return Probe->Markers[Id].CenterStage; }
	int32 Rejected(int32 Id) const { return Probe->Markers[Id].Rejected; }
	bool Capturing() const { return Probe->bCapturing; }
	FString Messages() const { return FString::Join(Probe->TestMessages, TEXT("\n")); }
	void ClearMessages() { Probe->TestMessages.Reset(); }
	void Fill(const TArray<FVector>& Stage, double ArrowYaw = 0)
	{
		for (int32 Index = 0; Index < Stage.Num(); ++Index)
		{
			Record(Index + 1, {Stage[Index], ArrowYaw, 0, 0.2, 40});
		}
	}
	void FillFit()
	{
		Probe->MarkerMinFrames = 1;
		Start();
		Fill(MarkerRectangle());
		Finish();
	}
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE1, "VRCalibrationKit.Marker.E1", MarkerFlags)
bool FVRCalE1::RunTest(const FString&)
{
	for (const FRotator Pose : {FRotator::ZeroRotator, FRotator(-40, 30, 0), FRotator(-22, 35, 15)})
	{
		const auto Model = MarkerFrame(FTransform(Pose, FVector(30, -70, 110))).Model;
		for (const FVector2D Pixel : {FVector2D(64, 640), FVector2D(920, 370), FVector2D(550, 465)})
		{
			const FVector World = Model.Pose.GetLocation() + 85 * Model.Ray(Pixel);
			TestTrue(TEXT("Pixel round trip < 0.01 px"), FVector2D::Distance(Pixel, Model.Project(World)) < 0.01);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE2, "VRCalibrationKit.Marker.E2", MarkerFlags)
bool FVRCalE2::RunTest(const FString&)
{
	for (const FRotator Pose : {FRotator::ZeroRotator, FRotator(-40, 30, 0), FRotator(-22, 35, 15)})
	{
		for (double Distance : {60.0, 120.0})
		{
			auto Image = MarkerFrame(FTransform(Pose, FVector(10, -22, 111)));
			const auto& Camera = Image.Model.Pose;
			const FVector Local(Distance, 6, 6);
			const FVector Center = Camera.TransformPosition(Local);
			const FQuat Tilt = Distance == 60 && Pose.Roll != 0 ? FRotator(12, -17, 6).Quaternion() : FQuat::Identity;
			DrawM1Marker(Image, 2, Center, Camera.TransformVectorNoScale(Tilt.GetRightVector()),
				Camera.TransformVectorNoScale(Tilt.GetUpVector()));
			int32 Count = 0;
			DetectVRCalMarkers(Image, [&](int32 Id, const FVector2f (&Corners)[4])
			{
				++Count;
				TestEqual(TEXT("Marker ID"), Id, 2);
				FVRCalMarkerObservation Found;
				if (TestTrue(TEXT("Solve rendered marker"), SolveVRCalMarker(Corners, 60, Image.Model, FTransform::Identity, Found)))
				{
					const double ErrorMm = FVector::Distance(Found.CenterStage, Center) * 10;
					TestTrue(FString::Printf(TEXT("Center error %.2f mm at %.0f cm"), ErrorMm, Distance),
						ErrorMm <= (Distance == 60 ? 2 : 4));
					TestTrue(TEXT("Reprojection <= 1 px"), Found.ReprojectionPx <= 1);
					TestTrue(TEXT("Center stays above optical axis"), Camera.InverseTransformPosition(Found.CenterStage).Z > 0);
				}
			});
			TestEqual(TEXT("One marker detected"), Count, 1);
		}
	}

	const FTransform Pawn(FRotator(0, 35, 0), FVector(-770, -530, 570));
	const FRotator FloorView(-50, 18, 0);
	const FVector FloorCenter = FVector::ZeroVector;
	constexpr double FloorDistanceCm = 60;
	const FTransform FloorCamera(Pawn.TransformRotation(FloorView.Quaternion()),
		Pawn.TransformPosition(FloorCenter - FloorDistanceCm * FloorView.Vector()));
	for (double Yaw : {0.0, 90.0, -135.0})
	{
		auto Image = MarkerFrame(FloorCamera);
		const FQuat MarkerWorld = Pawn.TransformRotation(FRotator(0, Yaw, 0).Quaternion());
		// Printed arrow points toward the marker's top edge (corners 0 and 1)
		DrawM1Marker(Image, 2, Pawn.TransformPosition(FloorCenter), MarkerWorld.GetRightVector(),
			MarkerWorld.GetForwardVector());
		int32 Count = 0;
		DetectVRCalMarkers(Image, [&](int32 Id, const FVector2f (&Corners)[4])
		{
			++Count;
			TestEqual(TEXT("Floor marker ID"), Id, 2);
			FVRCalMarkerObservation Found;
			if (TestTrue(TEXT("Solve rendered floor marker"), SolveVRCalMarker(Corners, 60, Image.Model, Pawn, Found)))
			{
				const double YawError = FMath::Abs(FMath::FindDeltaAngleDegrees(Yaw, Found.ArrowYawDeg));
				const double ErrorMm = FVector::Distance(Found.CenterStage, FloorCenter) * 10;
				TestTrue(FString::Printf(TEXT("Floor marker yaw %.0f deg: error %.2f deg"), Yaw, YawError), YawError <= 2);
				TestTrue(FString::Printf(TEXT("Floor marker yaw %.0f deg: tilt %.2f deg"), Yaw, Found.TiltDeg), Found.TiltDeg <= 2);
				TestTrue(FString::Printf(TEXT("Floor marker yaw %.0f deg: center error %.2f mm"), Yaw, ErrorMm), ErrorMm <= 2);
				TestTrue(TEXT("Floor marker reprojection <= 1 px"), Found.ReprojectionPx <= 1);
			}
		});
		TestEqual(FString::Printf(TEXT("One floor marker at yaw %.0f deg"), Yaw), Count, 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE3, "VRCalibrationKit.Marker.E3", MarkerFlags)
bool FVRCalE3::RunTest(const FString&)
{
	for (bool bMirrored : {true, false})
	{
		FMarkerFixture W;
		W.Probe->bMirrorProjection = bMirrored;
		W.Frame(MarkerFrame(FTransform(FRotator(-40, 30, 15), FVector(87, 54, 0))));
		W.Start();
		TestEqual(TEXT("Capture only works after expected projection"), W.Capturing(), bMirrored);
		TestTrue(TEXT("Check outcome shown"), W.Messages().Contains(bMirrored ?
			TEXT("Camera model check passed") : TEXT("Camera model mismatch")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE4, "VRCalibrationKit.Marker.E4", MarkerFlags)
bool FVRCalE4::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Start();
	auto Image = MarkerFrame();
	DrawM1Marker(Image, 1, FVector(60, -10, 0), FVector::RightVector, FVector::UpVector);
	W.Frame(Image);
	W.Frame(MoveTemp(Image));
	TestEqual(TEXT("Duplicate timestamp counted once"), W.Samples(1), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE5, "VRCalibrationKit.Marker.E5", MarkerFlags)
bool FVRCalE5::RunTest(const FString&)
{
	FMarkerFixture W;
	const FTransform Before = W.Pawn->GetActorTransform();
	W.Probe->MarkerSessionSeconds = 0.01;
	W.Start();
	for (int32 Id : {1, 2, 4})
	{
		for (int32 Index = 0; Index < 30; ++Index)
		{
			W.Record(Id, {MarkerRectangle()[Id - 1], 0, 0, 0.2, 45});
		}
	}
	W.Timeout();
	TestTrue(TEXT("Missing ID and count"), W.Messages().Contains(TEXT("Incomplete — missing ID 3 (0/30 frames)")));
	TestFalse(TEXT("No fit"), W.Fit().IsSet());
	TestTrue(TEXT("Pawn stays put"), Before.Equals(W.Pawn->GetActorTransform()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE6, "VRCalibrationKit.Marker.E6", MarkerFlags)
bool FVRCalE6::RunTest(const FString&)
{
	FMarkerFixture W;
	const auto Stage = MarkerRectangle();
	for (double PointLimitMm : {10.0, 1.0})
	{
		W.Probe->MarkerSpreadLimitMm = 20;
		(void)PointLimitMm;
		for (int32 OutlierCount : {3, 10})
		{
			W.ClearMessages();
			W.Start();
			for (int32 Index = 0; Index < 30; ++Index)
			{
				auto Samples = Stage;
				if (Index >= 30 - OutlierCount)
				{
					Samples[1].X += 4;
				}
				else if (Index < 5)
				{
					Samples[1].X -= 0.3;
				}
				else if (Index >= 22)
				{
					Samples[1].X += 0.3;
				}
				W.Fill(Samples);
			}
			W.Finish();
			if (OutlierCount == 3)
			{
				TestTrue(TEXT("Three outliers pass at 3 mm"), W.Fit().IsSet());
				TestTrue(TEXT("P80 spread and max pair reported separately"), W.Messages().Contains(
					TEXT("Marker 2 (Bolt 2) | spread 3.00 mm | max pair 43.00 mm | accepted 30")));
			}
			else
			{
				TestFalse(TEXT("Ten outliers prevent a fit"), W.Fit().IsSet());
				TestTrue(TEXT("ID 2 rejected at 40 mm"), W.Messages().Contains(
					TEXT("Marker 2 rejected: spread 40.00 mm")));
			}
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE7, "VRCalibrationKit.Marker.E7", MarkerFlags)
bool FVRCalE7::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Start();
	const FVRCalCameraModel Model = MarkerFrame().Model;
	for (double Depth : {70.0, 275.0})
	{
		FVector2f Corners[4] = {
			FVector2f(Model.Project(FVector(Depth, -3, 3))),
			FVector2f(Model.Project(FVector(Depth, 3, 3))),
			FVector2f(Model.Project(FVector(Depth, 3, -3))),
			FVector2f(Model.Project(FVector(Depth, -3, -3))),
		};
		if (Depth == 70)
		{
			Corners[0].X += 5;
		}
		FVRCalMarkerObservation Sample;
		if (TestTrue(TEXT("PnP result available for rejection"), SolveVRCalMarker(Corners, 60, Model, FTransform::Identity, Sample)))
		{
			TestTrue(TEXT("Wanted filter fired"), Depth == 70 ? Sample.ReprojectionPx > 1 : Sample.SidePx < 24);
			W.Record(1, Sample);
		}
	}
	TestEqual(TEXT("Both frames rejected"), W.Rejected(1), 2);
	TestEqual(TEXT("No frames accepted"), W.Samples(1), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE8, "VRCalibrationKit.Marker.E8", MarkerFlags)
bool FVRCalE8::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Start();
	auto Image = MarkerFrame();
	DrawM1Marker(Image, 1, FVector(60, -10, 0), FVector::RightVector, FVector::UpVector);
	DrawM1Marker(Image, 7, FVector(60, 10, 0), FVector::RightVector, FVector::UpVector);
	W.Frame(MoveTemp(Image));
	W.Finish();
	TestEqual(TEXT("Known ID counted"), W.Samples(1), 1);
	TestEqual(TEXT("Unknown ID ignored"), W.Samples(7), 0);
	TestFalse(TEXT("Unknown ID omitted from results"), W.Messages().Contains(TEXT("Marker 7")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE9, "VRCalibrationKit.Marker.E9", MarkerFlags)
bool FVRCalE9::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Probe->MarkerMinFrames = 1;
	W.Start();
	const auto World = MarkerRectangle();
	const FTransform Expected(FRotator(0, 1.5, 0), FVector(3, -2, 0));
	TArray<FVector> Stage;
	for (const FVector& Point : World)
	{
		Stage.Add(Expected.InverseTransformPosition(Point));
	}
	W.Fill(Stage, -1.5);
	W.Finish();
	FVRCalPointFit Direct;
	TestTrue(TEXT("Direct FitPoints"), FVRCalAlignment::FitPoints(Stage, World, 0, Direct));
	if (TestTrue(TEXT("Fit available"), W.Fit().IsSet()))
	{
		TestTrue(TEXT("Same as FitPoints"), W.Fit()->Pawn.Equals(Direct.Pawn, 0.01));
		TestTrue(TEXT("Known translation and rotation"), W.Fit()->Pawn.Equals(Expected, 0.0001));
	}
	const FString At70 = FString::Printf(TEXT("at 70 cm %.2f cm"), 70 * FMath::Tan(FMath::DegreesToRadians(1.5)));
	TestTrue(TEXT("Reported delta and 70 cm equivalent"), W.Messages().Contains(
		TEXT("dX +3.00 cm | dY -2.00 cm | dYaw +1.50 deg | ") + At70));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE10, "VRCalibrationKit.Marker.E10", MarkerFlags)
bool FVRCalE10::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Probe->MarkerMinFrames = 1;
	W.Probe->MarkerHeightOffsetCm = 1.5;
	W.Start();
	auto Stage = MarkerRectangle();
	for (FVector& Point : Stage) { Point.Z += 1.5; }
	W.Fill(Stage);
	W.Finish();
	if (TestTrue(TEXT("Fit available"), W.Fit().IsSet()))
	{
		for (double Height : W.Fit()->HeightCm)
		{
			TestTrue(TEXT("Cap thickness subtracted"), FMath::IsNearlyZero(Height, 0.01));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE11, "VRCalibrationKit.Marker.E11", MarkerFlags)
bool FVRCalE11::RunTest(const FString&)
{
	FMarkerFixture W;
	const FTransform Before(FRotator(0, 14, 0), FVector(15, 20, 30));
	W.Pawn->SetActorTransform(Before);
	W.Apply();
	TestTrue(TEXT("Cannot apply with no fit"), W.Messages().Contains(TEXT("No marker fit")) &&
		W.Pawn->GetActorTransform().Equals(Before));
	W.FillFit();
	W.Apply();
	TestTrue(TEXT("Preview transform applied"), W.Pawn->GetActorTransform().Equals(FTransform::Identity));
	W.Apply();
	W.Restore();
	TestTrue(TEXT("Original transform restored, even after repeated G"), W.Pawn->GetActorTransform().Equals(Before));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE12, "VRCalibrationKit.Marker.E12", MarkerFlags)
bool FVRCalE12::RunTest(const FString&)
{
	FMarkerFixture W;
	const FString Path = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Calibration/Alignment.json"));
	const bool bExisted = IFileManager::Get().FileExists(*Path);
	const FDateTime Timestamp = IFileManager::Get().GetTimeStamp(*Path);
	TArray<uint8> Before, After;
	if (bExisted)
	{
		TestTrue(TEXT("Read existing file"), FFileHelper::LoadFileToArray(Before, *Path));
	}
	const auto State = W.Settings->State;
	const FString Reason = W.Settings->Reason;
	W.FillFit();
	W.Apply();
	W.Restore();
	TestEqual(TEXT("File presence"), IFileManager::Get().FileExists(*Path), bExisted);
	if (bExisted)
	{
		TestTrue(TEXT("File bytes preserved"), FFileHelper::LoadFileToArray(After, *Path) && Before == After);
		TestTrue(TEXT("Modification timestamp preserved"), IFileManager::Get().GetTimeStamp(*Path) == Timestamp);
	}
	TestTrue(TEXT("State and reason preserved"), W.Settings->State == State && W.Settings->Reason == Reason);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE14, "VRCalibrationKit.Marker.E14", MarkerFlags)
bool FVRCalE14::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Start();
	W.Fill(MarkerRectangle());
	FCoreDelegates::VRHeadsetRecenter.Broadcast();
	TestFalse(TEXT("Recenter stops capture"), W.Capturing());
	TestEqual(TEXT("Recenter clears samples"), W.Samples(1), 0);
	TestTrue(TEXT("Recenter reason"), W.Messages().Contains(TEXT("Recenter — marker capture canceled")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE15, "VRCalibrationKit.Marker.E15", MarkerFlags)
bool FVRCalE15::RunTest(const FString&)
{
	FMarkerFixture W(false, true);
	if (W.Mruk)
	{
		TestFalse(TEXT("World Lock disabled during probe"), W.Mruk->EnableWorldLock);
		W.World->EndPlay(EEndPlayReason::Quit);
		TestEqual(TEXT("Original World Lock restored"), W.Mruk->EnableWorldLock, W.bOriginalWorldLock);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE17, "VRCalibrationKit.Marker.E17", MarkerFlags)
bool FVRCalE17::RunTest(const FString&)
{
	FMarkerFixture W(false);
	W.Start();
	TestFalse(TEXT("M refused"), W.Capturing());
	TestTrue(TEXT("Link settings hint"), W.Messages().Contains(TEXT("Passthrough over Link, camera API permission")));
	W.Apply();
	TestTrue(TEXT("G responds"), W.Messages().Contains(TEXT("No marker fit")));
	W.Restore();
	TestFalse(TEXT("H leaves pawn unchanged with no preview"), W.Fit().IsSet());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE18, "VRCalibrationKit.Marker.E18", MarkerFlags)
bool FVRCalE18::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Probe->MarkerMinFrames = 1;
	for (int32 Case : {0, 1, 2, 3})
	{
		W.ClearMessages();
		W.Start();
		const auto Points = MarkerRectangle();
		for (int32 Index = 0; Index < Points.Num(); ++Index)
		{
			const int32 Position = Case == 1 || Case == 3 ? (Index + 2) % 4 : Index;
			const double Yaw = Case == 3 ? 180 : (Case == 2 && Index == 2 ? 90 : 0);
			W.Record(Index + 1, {Points[Position], Yaw, 0, 0.2, 50});
		}
		W.Finish();
		TestEqual(FString::Printf(TEXT("D16 fit presence for E18 case %d"), Case + 1), W.Fit().IsSet(), Case == 0 || Case == 3);
		if (Case == 1 || Case == 2)
		{
			TestTrue(TEXT("Specific marker and angle reported"), W.Messages().Contains(Case == 1 ?
				TEXT("Marker 1 arrow 180 deg off car front") : TEXT("Marker 3 arrow 90 deg off car front")));
		}
	}

	W.Car->SetActorRotation(FRotator(0, 180, 0));
	TArray<FVector> RotatedPoints = MarkerRectangle();
	for (FVector& Point : RotatedPoints)
	{
		Point = W.Car->GetActorTransform().TransformPosition(Point);
	}
	for (const FVector Direction : {FVector::ForwardVector, -FVector::ForwardVector})
	{
		W.Probe->MarkerArrowLocal = Direction;
		W.ClearMessages();
		W.Start();
		W.Fill(RotatedPoints);
		W.Finish();
		TestEqual(TEXT("World +X arrows fit only with car-local -X"), W.Fit().IsSet(), Direction.X < 0);
		if (Direction.X > 0)
		{
			for (int32 Id = 1; Id <= RotatedPoints.Num(); ++Id)
			{
				TestTrue(FString::Printf(TEXT("Marker %d rejected at 180 deg"), Id),
					W.Messages().Contains(FString::Printf(TEXT("Marker %d arrow 180 deg off car front"), Id)));
			}
		}
	}
	for (const FVector Direction : {FVector::ZeroVector, FVector::UpVector})
	{
		W.Probe->MarkerArrowLocal = Direction;
		W.ClearMessages();
		W.Start();
		TestFalse(TEXT("Invalid marker arrow prevents capture"), W.Capturing());
		TestTrue(TEXT("Invalid marker arrow reason"), W.Messages().Contains(TEXT("Marker arrow direction invalid")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE19, "VRCalibrationKit.Marker.E19", MarkerFlags)
bool FVRCalE19::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Start();
	auto Image = MarkerFrame();
	DrawM1Marker(Image, 1, FVector(60, -10, 0), FVector::RightVector, FVector::UpVector);
	W.Frame(Image);
	Image.Model.Pose.SetRotation(FRotator(0, 2, 0).Quaternion());
	Image.Timestamp += FTimespan::FromMilliseconds(33);
	W.Frame(MoveTemp(Image));
	TestEqual(TEXT("Moving frame rejected"), W.Rejected(1), 1);
	TestEqual(TEXT("Still frame accepted"), W.Samples(1), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE20, "VRCalibrationKit.Marker.E20", MarkerFlags)
bool FVRCalE20::RunTest(const FString&)
{
	FMarkerFixture W;
	const FTransform Pawn(FRotator(0, 35, 0), FVector(-770, -530, 570));
	W.Pawn->SetActorTransform(Pawn);
	W.Start();
	auto Image = MarkerFrame(Pawn);
	const FVector Stage(60, 6, 6);
	DrawM1Marker(Image, 1, Pawn.TransformPosition(Stage), Pawn.GetRotation().GetRightVector(), FVector::UpVector);
	W.Frame(MoveTemp(Image));
	if (TestEqual(TEXT("One accepted sample"), W.Samples(1), 1))
	{
		TestTrue(FString::Printf(TEXT("Center converted to Stage: %s"), *W.Center(1).ToString()), W.Center(1).Equals(Stage, 0.1));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE21, "VRCalibrationKit.Marker.E21", MarkerFlags)
bool FVRCalE21::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Probe->MarkerMinFrames = 1;
	const auto Rectangle = MarkerRectangle();
	const TArray<FVector> PointLocal = {Rectangle[0], Rectangle[3], Rectangle[2], Rectangle[1]};
	TArray<UVRCalAlignPointComponent*> Points;
	W.Car->GetComponents(Points);
	for (auto* Point : Points)
	{
		Point->SetRelativeLocation(PointLocal[Point->Order - 1]);
	}
	auto Stage = PointLocal;
	Stage[0].X -= 1;
	Stage[1].X -= 1;
	Stage[2].X += 1;
	Stage[3].X += 1;
	for (double Yaw : {0.0, 90.0})
	{
		W.Car->SetActorRotation(FRotator(0, Yaw, 0));
		W.ClearMessages();
		W.Start();
		W.Fill(Stage);
		W.Finish();
		TestTrue(TEXT("Widened rectangle fits"), W.Fit().IsSet());
		const FString Messages = W.Messages();
		for (int32 Index = 0; Index < Stage.Num(); ++Index)
		{
			const FVector& Center = Stage[Index];
			TestTrue(FString::Printf(TEXT("Marker %d Stage center and car-local X at car yaw %.0f"), Index + 1, Yaw),
				Messages.Contains(FString::Printf(
					TEXT("Marker %d | Stage (%.2f, %.2f, %.2f) cm | car-local residual X %+.2f cm"),
					Index + 1, Center.X, Center.Y, Center.Z, Center.X - PointLocal[Index].X)));
		}
		for (const TCHAR* Pair : {TEXT("1-4"), TEXT("2-3")})
		{
			TestTrue(TEXT("Long side grows by 2 cm"), Messages.Contains(
				FString::Printf(TEXT("Marker pair %s | XY distance delta +2.00 cm"), Pair)));
		}
		for (const TCHAR* Pair : {TEXT("1-2"), TEXT("3-4")})
		{
			TestTrue(TEXT("Short side stays the same"),
				Messages.Contains(FString::Printf(TEXT("Marker pair %s | XY distance delta +0.00 cm"), Pair)) ||
				Messages.Contains(FString::Printf(TEXT("Marker pair %s | XY distance delta -0.00 cm"), Pair)));
		}
	}
	return true;
}

// Multi-view capture: half the frames from the first viewpoint, half from one MarkerMinViewSpreadDeg away
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE22, "VRCalibrationKit.Marker.E22", MarkerFlags)
bool FVRCalE22::RunTest(const FString&)
{
	FMarkerFixture W;
	W.Probe->MarkerMinViewSpreadDeg = 15;
	W.Probe->MarkerMinFrames = 4;
	W.Start();
	const auto Points = MarkerRectangle();
	const auto Seen = [&Points](int32 Id, double ViewYawDeg)
	{
		return FVRCalMarkerObservation{Points[Id - 1], 0, 0, 0.2, 40, FRotator(0, ViewYawDeg, 0).RotateVector(FVector(-1, 0, 0))};
	};

	for (int32 Frame = 0; Frame < 3; ++Frame)
	{
		W.Record(1, Seen(1, 0));
	}
	TestEqual(TEXT("First viewpoint capped at half the frames"), W.Samples(1), 2);
	W.Record(1, Seen(1, 10));
	TestEqual(TEXT("10 deg still counts as the first viewpoint"), W.Samples(1), 2);
	TestTrue(TEXT("User asked to move"), W.Messages().Contains(
		TEXT("Marker 1: move your head sideways about 15 deg to see it from a second viewpoint")));
	W.Record(1, Seen(1, 20));
	W.Record(1, Seen(1, -20));
	TestEqual(TEXT("Second viewpoint fills the rest"), W.Samples(1), 4);

	FVRCalMarkerObservation NoView = Seen(2, 0);
	NoView.ViewDirStage = FVector::ZeroVector;
	W.Record(2, NoView);
	TestEqual(TEXT("Frame without a viewpoint rejected"), W.Rejected(2), 1);
	for (int32 Id : {2, 3, 4})
	{
		W.Record(Id, Seen(Id, 0));
		W.Record(Id, Seen(Id, 0));
	}
	for (int32 Id : {3, 4})
	{
		W.Record(Id, Seen(Id, 20));
		W.Record(Id, Seen(Id, 20));
	}
	W.Finish();
	TestFalse(TEXT("No fit with one viewpoint for ID 2"), W.Fit().IsSet());
	TestTrue(TEXT("Missing viewpoint reported"), W.Messages().Contains(
		TEXT("Incomplete — ID 2 needs two viewpoints 15 deg apart (first 2/2, second 0/2 frames)")));
	TestTrue(TEXT("View spread reported"), W.Messages().Contains(TEXT("accepted 4 | rejected 0 | mean reprojection 0.20 px | view spread 20.0 deg")));

	W.Record(2, Seen(2, 25));
	W.Record(2, Seen(2, 25));
	W.Finish();
	TestTrue(TEXT("Fit once every marker has two viewpoints"), W.Fit().IsSet());
	return true;
}

// Larger markers localize better (same tilted marker at 120 cm), and the view direction points back at the camera
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVRCalE23, "VRCalibrationKit.Marker.E23", MarkerFlags)
bool FVRCalE23::RunTest(const FString&)
{
	const FTransform Pawn(FRotator(0, 35, 0), FVector(-77, 53, 0));
	for (const FRotator Pose : {FRotator::ZeroRotator, FRotator(-30, 25, 0)})
	{
		TMap<double, double> ErrorsMm;
		for (double SideMm : {60.0, 120.0})
		{
			auto Image = MarkerFrame(FTransform(Pose, FVector(10, -22, 111)));
			const auto& Camera = Image.Model.Pose;
			const FQuat Tilt = FRotator(15, -20, 5).Quaternion();
			const FVector Center = Camera.TransformPosition(FVector(120, 4, -3));
			DrawM1Marker(Image, 3, Center, Camera.TransformVectorNoScale(Tilt.GetRightVector()),
				Camera.TransformVectorNoScale(Tilt.GetUpVector()), SideMm / 60);
			int32 Count = 0;
			DetectVRCalMarkers(Image, [&](int32 Id, const FVector2f (&Corners)[4])
			{
				++Count;
				FVRCalMarkerObservation Found;
				if (TestTrue(TEXT("Solve rendered marker"), SolveVRCalMarker(Corners, SideMm, Image.Model, Pawn, Found)))
				{
					const FVector Expected = Pawn.InverseTransformPosition(Center);
					const double ErrorMm = FVector::Distance(Found.CenterStage, Expected) * 10;
					ErrorsMm.Add(SideMm, ErrorMm);
					AddInfo(FString::Printf(TEXT("%.0f mm marker at 120 cm: center error %.2f mm"), SideMm, ErrorMm));
					TestTrue(FString::Printf(TEXT("%.0f mm marker center error %.2f mm <= 5 mm"), SideMm, ErrorMm), ErrorMm <= 5);
					TestTrue(TEXT("Reprojection <= 1 px"), Found.ReprojectionPx <= 1);
					const FVector ExpectedView = (Pawn.InverseTransformPosition(Camera.GetLocation()) - Expected).GetSafeNormal();
					TestTrue(TEXT("View direction points at the camera in Stage space"),
						FVector::DotProduct(Found.ViewDirStage, ExpectedView) > FMath::Cos(FMath::DegreesToRadians(0.5)));
				}
			});
			TestEqual(TEXT("One marker detected"), Count, 1);
		}
		if (ErrorsMm.Num() == 2)
		{
			TestTrue(FString::Printf(TEXT("120 mm error %.2f mm is at most 60%% of 60 mm error %.2f mm"), ErrorsMm[120.0], ErrorsMm[60.0]),
				ErrorsMm[120.0] <= 0.6 * ErrorsMm[60.0]);
		}
	}
	return true;
}

#endif
