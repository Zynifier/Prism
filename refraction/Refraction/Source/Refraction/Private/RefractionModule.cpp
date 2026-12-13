// Refraction editor module.
//
// The editor side is deliberately small: a "Refract" entry on assets and
// folders in the Content Browser, and a background poller that picks up
// imports started from Prism ("Export to UE"). Every setting lives in Prism.

#include "Modules/ModuleManager.h"
#include "Blueprint/UserWidget.h"
#include "Components/Widget.h"
#include "UObject/UObjectIterator.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ContentBrowserMenuContexts.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/App.h"
#include "ToolMenus.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/Text/STextBlock.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateStyle.h"
#include "Styling/SlateStyleRegistry.h"
#include "Containers/Ticker.h"
#include "Editor.h"
#include "UObject/UObjectGlobals.h"

#include "ImportSession.h"
#include "RefractionImportCommandlet.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "PrismClient.h"

#define LOCTEXT_NAMESPACE "Refraction"

namespace Refraction
{
	static TSharedPtr<FSlateStyleSet> Style;

	static void Notify(const FText& Text, bool bSuccess)
	{
		FNotificationInfo Info(Text);
		Info.ExpireDuration = bSuccess ? 4.f : 8.f;
		Info.bUseSuccessFailIcons = true;
		Info.Image = bSuccess ? FAppStyle::GetBrush("Icons.SuccessWithColor") : FAppStyle::GetBrush("Icons.ErrorWithColor");
		FSlateNotificationManager::Get().AddNotification(Info);
	}

	/**
	 * Live imports: one session at a time, advanced a slice per frame from the core ticker so the
	 * editor stays usable. Jobs that arrive meanwhile wait in a queue. Progress and Cancel live in
	 * one notification.
	 */
	class FLiveImports
	{
	public:
		static FLiveImports& Get()
		{
			static FLiveImports Instance;
			return Instance;
		}

		void Enqueue(const TArray<FString>& Paths, int32 Depth, int64 JobId)
		{
			Queue.Add({ Paths, Depth, JobId });
			if (!TickHandle.IsValid())
			{
				TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FLiveImports::OnTick));
			}
			UpdateNotification();
		}

		void Shutdown()
		{
			if (TickHandle.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
			TickHandle.Reset();
			Queue.Reset();
			// The editor is closing: stop without saving; the session waits for its own fetches.
			Session.Reset();
			CloseNotification(false);
		}

	private:
		struct FJob { TArray<FString> Paths; int32 Depth; int64 JobId; };
		TArray<FJob> Queue;
		TUniquePtr<FImportSession> Session;
		FTSTicker::FDelegateHandle TickHandle;
		TSharedPtr<SNotificationItem> Item;

		bool OnTick(float)
		{
			// Imports touch UObjects; pause while the editor is busy with play-in-editor or saving.
			if (GIsSavingPackage || IsGarbageCollecting() || (GEditor && GEditor->PlayWorld)) return true;
			if (!Session)
			{
				if (Queue.Num() == 0)
				{
					TickHandle.Reset();
					return false;
				}
				const FJob Job = Queue[0];
				Queue.RemoveAt(0);
				Session = MakeUnique<FImportSession>();
				Session->Start(Job.Paths, Job.Depth, Job.JobId);
			}
			// About a frame's worth of import work; one large asset can still take longer.
			const bool bDone = Session->Tick(0.012);
			UpdateNotification();
			if (bDone)
			{
				Report(*Session);
				Session.Reset();
				if (Queue.Num() == 0) CloseNotification(true);
			}
			return true;
		}

		FText StatusText() const
		{
			if (!Session) return LOCTEXT("Queued", "Refraction: starting import...");
			FText Text = Session->IsResolving()
				? LOCTEXT("Resolving", "Refraction: finding assets and references...")
				: FText::Format(LOCTEXT("Progress", "Refraction: {0} / {1}"), Session->NumDone(), Session->NumTotal());
			if (Queue.Num() > 0) Text = FText::Format(LOCTEXT("ProgressQueued", "{0} ({1} more queued)"), Text, Queue.Num());
			return Text;
		}

		void UpdateNotification()
		{
			if (!Item.IsValid())
			{
				FNotificationInfo Info(StatusText());
				Info.bFireAndForget = false;
				Info.FadeOutDuration = 0.5f;
				Info.ExpireDuration = 0.f;
				Info.Image = Style ? Style->GetBrush("Refraction.Icon") : nullptr;
				Info.ButtonDetails.Add(FNotificationButtonInfo(LOCTEXT("CancelImport", "Cancel"), LOCTEXT("CancelImportTip", "Stop after the current asset; what was imported is kept."),
					FSimpleDelegate::CreateLambda([this]()
					{
						Queue.Reset();
						if (Session) Session->Cancel();
					}), SNotificationItem::CS_Pending));
				Item = FSlateNotificationManager::Get().AddNotification(Info);
				if (Item) Item->SetCompletionState(SNotificationItem::CS_Pending);
				return;
			}
			Item->SetText(StatusText());
			if (Session && !Session->CurrentTarget().IsEmpty()) Item->SetSubText(FText::FromString(Session->CurrentTarget()));
		}

		void CloseNotification(bool bSuccess)
		{
			if (!Item.IsValid()) return;
			Item->SetCompletionState(bSuccess ? SNotificationItem::CS_Success : SNotificationItem::CS_None);
			Item->ExpireAndFadeout();
			Item.Reset();
		}

		static void Report(const FImportSession& S)
		{
			const FImportReport& R = S.Report;
			if (!S.Succeeded())
			{
				Notify(FText::Format(LOCTEXT("Failed", "Refraction: {0}"), FText::FromString(S.GetError())), false);
			}
			else
			{
				Notify(FText::Format(LOCTEXT("Done", "Refraction imported {0} asset(s){1}"), R.Imported,
					R.Failed.Num() > 0 ? FText::Format(LOCTEXT("DoneFailed", ", {0} failed (see Output Log)"), R.Failed.Num()) : FText::GetEmpty()),
					R.Failed.Num() == 0);
			}
			for (const TPair<FString, FString>& F : R.Failed)
			{
				UE_LOG(LogTemp, Warning, TEXT("Refraction: %s: %s"), *F.Key, *F.Value);
			}
		}
	};

	/** Queues an import; it runs in the background while the editor stays usable. */
	void RunImport(const TArray<FString>& Paths, int32 Depth, int64 JobId)
	{
		FLiveImports::Get().Enqueue(Paths, Depth, JobId);
	}

	/** Every reference when Prism's Import references is on, none when it is off. */
	static int32 SettingsDepth()
	{
		FRefractionSettings S;
		FString Error;
		if (!S.Load(Error)) return MAX_int32;
		return S.ReferenceDepth();
	}

	// ------------------------------------------------------------------ job poller

	static FString UrlEncode(const FString& In)
	{
		FString Out;
		FTCHARToUTF8 Utf8(*In);
		for (int32 I = 0; I < Utf8.Length(); ++I)
		{
			const uint8 C = (uint8)Utf8.Get()[I];
			if (FChar::IsAlnum((TCHAR)C) || C == '-' || C == '_' || C == '.') Out.AppendChar((TCHAR)C);
			else Out += FString::Printf(TEXT("%%%02X"), C);
		}
		return Out;
	}

	class FJobPoller : public FRunnable
	{
	public:
		FJobPoller() { Thread = FRunnableThread::Create(this, TEXT("RefractionJobPoller"), 0, TPri_BelowNormal); }
		virtual ~FJobPoller() override
		{
			bStop = true;
			if (Thread)
			{
				Thread->WaitForCompletion();
				delete Thread;
			}
		}

		virtual uint32 Run() override
		{
			const FString Project = FApp::GetProjectName();
			const FString Engine = FString::Printf(TEXT("%d.%d"), FEngineVersion::Current().GetMajor(), FEngineVersion::Current().GetMinor());
			const FString Query = FString::Printf(TEXT("?project=%s&engine=%s"), *UrlEncode(Project), *Engine);
			while (!bStop)
			{
				FPrismClient& Client = FPrismClient::Get();
				if (!Client.IsConfigured() && !Client.Discover())
				{
					Sleep(3.0);
					continue;
				}
				// Long-poll: Prism answers within ~20 s, sooner when a job is queued.
				FPrismResponse R = Client.GetJson(TEXT("/v1/jobs/next") + Query, 30.f);
				if (bStop) break;
				if (R.Status == 204) continue;
				if (!R.Ok())
				{
					Client.Reset();
					Client.Discover();
					Sleep(3.0);
					continue;
				}
				TSharedPtr<FRJDoc> Doc = MakeShared<FRJDoc>();
				if (!Doc->Parse(R.Body.GetData(), R.Body.Num())) continue;
				const FRJ Job = Doc->Root();
				TArray<FString> Paths;
				for (int32 I = 0; I < Job.Get(TEXT("paths")).Num(); ++I) Paths.Add(Job.Get(TEXT("paths"))[I].AsString());
				const int32 Depth = (int32)Job.GetInt(TEXT("depth"));
				const int64 Id = Job.GetInt(TEXT("id"));
				AsyncTask(ENamedThreads::GameThread, [Paths, Depth, Id]() { RunImport(Paths, Depth, Id); });
			}
			return 0;
		}

		virtual void Stop() override { bStop = true; }

	private:
		void Sleep(double Seconds) const
		{
			const double End = FPlatformTime::Seconds() + Seconds;
			while (!bStop && FPlatformTime::Seconds() < End) FPlatformProcess::Sleep(0.1f);
		}

		FRunnableThread* Thread = nullptr;
		TAtomic<bool> bStop{ false };
	};

	// ------------------------------------------------------------------ folder prompt

	static void ShowFolderPrompt(const FString& Folder)
	{
		// Count what Prism has under the folder before importing.
		FPrismFrame Frame;
		FString Error;
		int32 Count = -1;
		TSharedRef<FRefractionSettings> Settings = MakeShared<FRefractionSettings>();
		Settings->Load(Error);
		const FString Source = Settings->Unredirect(Folder);
		if (FPrismClient::Get().Call(FString::Printf(TEXT("{\"op\":\"folder\",\"path\":\"%s\",\"recursive\":true}"), *RJEscape(Source)), Frame, Error))
		{
			Count = Frame.Head().Get(TEXT("packages")).Num();
		}

		TSharedPtr<bool> bRecursive = MakeShared<bool>(true);
		TSharedRef<SWindow> Window = SNew(SWindow)
			.Title(LOCTEXT("FolderTitle", "Refract Folder"))
			.SizingRule(ESizingRule::Autosized)
			.SupportsMaximize(false)
			.SupportsMinimize(false);

		const FText Status = Count < 0
			? FText::Format(LOCTEXT("NoPrism", "Prism is not reachable: {0}"), FText::FromString(Error))
			: FText::Format(LOCTEXT("Found", "{0} package(s) in the game under this folder."), Count);

		Window->SetContent(
			SNew(SBox).Padding(16.f).MinDesiredWidth(420.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)
				[
					SNew(STextBlock).Text(FText::FromString(Folder)).Font(FAppStyle::GetFontStyle("BoldFont"))
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 10)
				[
					SNew(STextBlock).Text(Status).AutoWrapText(true)
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 12)
				[
					SNew(SCheckBox)
					.IsChecked(ECheckBoxState::Checked)
					.OnCheckStateChanged_Lambda([bRecursive](ECheckBoxState S) { *bRecursive = S == ECheckBoxState::Checked; })
					[
						SNew(STextBlock).Text(LOCTEXT("Sub", "Include subfolders"))
					]
				]
				+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
					[
						SNew(SButton)
						.Text(LOCTEXT("Import", "Import"))
						.IsEnabled(Count > 0)
						.OnClicked_Lambda([Window, Source, bRecursive]()
						{
							Window->RequestDestroyWindow();
							FPrismFrame List;
							FString Err;
							if (!FPrismClient::Get().Call(FString::Printf(TEXT("{\"op\":\"folder\",\"path\":\"%s\",\"recursive\":%s}"),
								*RJEscape(Source), *bRecursive ? TEXT("true") : TEXT("false")), List, Err))
							{
								Notify(FText::FromString(Err), false);
								return FReply::Handled();
							}
							TArray<FString> Paths;
							const FRJ Packages = List.Head().Get(TEXT("packages"));
							for (int32 I = 0; I < Packages.Num(); ++I) Paths.Add(Packages[I].GetString(TEXT("path")));
							RunImport(Paths, SettingsDepth(), 0);
							return FReply::Handled();
						})
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton)
						.Text(LOCTEXT("Cancel", "Cancel"))
						.OnClicked_Lambda([Window]() { Window->RequestDestroyWindow(); return FReply::Handled(); })
					]
				]
			]);
		FSlateApplication::Get().AddModalWindow(Window, nullptr);
	}

	// ------------------------------------------------------------------ style

	static void RegisterStyle()
	{
		TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("Refraction"));
		if (!Plugin) return;
		Style = MakeShared<FSlateStyleSet>("RefractionStyle");
		Style->SetContentRoot(Plugin->GetBaseDir() / TEXT("Resources"));
		Style->Set("Refraction.Icon", new FSlateImageBrush(Style->RootToContentDir(TEXT("Icon128"), TEXT(".png")), FVector2D(16.f, 16.f)));
		FSlateStyleRegistry::RegisterSlateStyle(*Style);
	}

	static FSlateIcon Icon()
	{
		return Style ? FSlateIcon(Style->GetStyleSetName(), "Refraction.Icon") : FSlateIcon();
	}
}

namespace Refraction
{
	/** A module built from this project rather than shipped with the engine. */
	bool IsProjectModule(FName Module)
	{
		FModuleStatus Status;
		return FModuleManager::Get().QueryModule(Module, Status) && !Status.FilePath.IsEmpty()
			&& FPaths::IsUnderDirectory(FPaths::ConvertRelativePathToFull(Status.FilePath), FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()));
	}

	/**
	 * Cooking strips metadata, so a game's native widget classes rebuilt from it have lost the
	 * BindWidget marks on their widget properties. The widget compiler then declares a variable
	 * of the same name for the Blueprint's widget, and fails ("Tried to create a property ...
	 * but another object already exists"); named slots are always variables, so this cannot be
	 * worked around in the Blueprint. The widget properties of the project's own widget classes
	 * get BindWidgetOptional back: the widget of that name fills them, as it does at runtime.
	 */
	void RestoreBindWidgetMetadata(FName OnlyModule = NAME_None)
	{
#if WITH_METADATA
		for (TObjectIterator<UClass> It; It; ++It)
		{
			UClass* Class = *It;
			if (!Class->HasAnyClassFlags(CLASS_Native) || !Class->IsChildOf(UUserWidget::StaticClass())) continue;
			const FName Module = FPackageName::GetShortFName(Class->GetOutermost()->GetFName());
			if ((!OnlyModule.IsNone() && Module != OnlyModule) || !IsProjectModule(Module)) continue;
			for (TFieldIterator<FObjectPropertyBase> P(Class, EFieldIteratorFlags::ExcludeSuper); P; ++P)
			{
				if (!P->PropertyClass || !P->PropertyClass->IsChildOf(UWidget::StaticClass())) continue;
				if (P->HasMetaData(TEXT("BindWidget")) || P->HasMetaData(TEXT("BindWidgetOptional"))) continue;
				P->SetMetaData(TEXT("BindWidgetOptional"), TEXT(""));
			}
		}
#endif
	}
}

class FRefractionModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		Refraction::RegisterStyle();
		// Game modules can load after this plugin: their classes get the marks as they come.
		Refraction::RestoreBindWidgetMetadata();
		FModuleManager::Get().OnModulesChanged().AddLambda([](FName Module, EModuleChangeReason Reason)
		{
			if (Reason == EModuleChangeReason::ModuleLoaded) Refraction::RestoreBindWidgetMetadata(Module);
		});
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FRefractionModule::RegisterMenus));
		if (!IsRunningCommandlet()) Poller = MakeUnique<Refraction::FJobPoller>();

		// The commandlet's import inside a running editor, to watch it and look at the result:
		//   Refraction.Import -pathsfile=<file> [-depth=N] [-overwrite] [-report=<file>] [-verifymaterials]
		//   Refraction.Import -queue=<file>   (one parameter line per import, run in order)
		// Runs on the next tick, so it can be passed to the editor with -ExecCmds.
		ImportCommand = MakeUnique<FAutoConsoleCommand>(TEXT("Refraction.Import"),
			TEXT("Import from Prism: -pathsfile=<file> [-depth=N] [-overwrite] [-report=<file>] [-verifymaterials], or -queue=<file of parameter lines>; -quit closes the editor afterwards"),
			FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
			{
				const FString Params = FString::Join(Args, TEXT(" "));
				FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Params](float)
				{
					TArray<FString> Runs;
					FString Queue;
					if (FParse::Value(*Params, TEXT("queue="), Queue, false))
					{
						FFileHelper::LoadFileToStringArray(Runs, *Queue.TrimQuotes());
						Runs.RemoveAll([](const FString& L) { return L.TrimStartAndEnd().IsEmpty(); });
					}
					else
					{
						Runs.Add(Params);
					}
					for (const FString& Run : Runs)
					{
						UE_LOG(LogTemp, Display, TEXT("Refraction.Import %s"), *Run);
						RefractionRunImport(Run);
					}
					UE_LOG(LogTemp, Display, TEXT("Refraction.Import: %d import(s) done"), Runs.Num());
					if (FParse::Param(*Params, TEXT("quit"))) FPlatformMisc::RequestExit(false, TEXT("Refraction.Import -quit"));
					return false;
				}), 1.0f);
			}));
	}

	virtual void ShutdownModule() override
	{
		Poller.Reset();
		ImportCommand.Reset();
		Refraction::FLiveImports::Get().Shutdown();
		FPrismClient::Get().Reset();
		UToolMenus::UnRegisterStartupCallback(this);
		UToolMenus::UnregisterOwner(this);
		if (Refraction::Style)
		{
			FSlateStyleRegistry::UnRegisterSlateStyle(*Refraction::Style);
			Refraction::Style.Reset();
		}
	}

private:
	TUniquePtr<Refraction::FJobPoller> Poller;
	TUniquePtr<FAutoConsoleCommand> ImportCommand;

	void RegisterMenus()
	{
		FToolMenuOwnerScoped Owner(this);

		if (UToolMenu* AssetMenu = UToolMenus::Get()->ExtendMenu("ContentBrowser.AssetContextMenu"))
		{
			FToolMenuSection& Section = AssetMenu->FindOrAddSection("GetAssetActions");
			Section.AddDynamicEntry("Refraction", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const UContentBrowserAssetContextMenuContext* Ctx = InSection.FindContext<UContentBrowserAssetContextMenuContext>();
				if (!Ctx || Ctx->SelectedAssets.Num() == 0) return;
				TArray<FString> Packages;
				for (const FAssetData& A : Ctx->SelectedAssets) Packages.AddUnique(A.PackageName.ToString());
				InSection.AddMenuEntry("Refract",
					LOCTEXT("Refract", "Refract"),
					LOCTEXT("RefractTip", "Re-import the selected assets from the game loaded in Prism."),
					Refraction::Icon(),
					FUIAction(FExecuteAction::CreateLambda([Packages]()
					{
						FRefractionSettings S;
						FString Error;
						if (!S.Load(Error))
						{
							Refraction::Notify(FText::FromString(Error), false);
							return;
						}
						TArray<FString> Sources;
						for (const FString& P : Packages) Sources.Add(S.Unredirect(P));
						Refraction::RunImport(Sources, S.ReferenceDepth(), 0);
					})));
			}));
		}

		if (UToolMenu* FolderMenu = UToolMenus::Get()->ExtendMenu("ContentBrowser.FolderContextMenu"))
		{
			FToolMenuSection& Section = FolderMenu->FindOrAddSection("PathViewFolderOptions");
			Section.AddDynamicEntry("RefractionFolder", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const UContentBrowserFolderContext* Ctx = InSection.FindContext<UContentBrowserFolderContext>();
				if (!Ctx || Ctx->GetSelectedPackagePaths().Num() != 1) return;
				const FString Folder = Ctx->GetSelectedPackagePaths()[0];
				InSection.AddMenuEntry("RefractFolder",
					LOCTEXT("RefractFolder", "Refract Folder..."),
					LOCTEXT("RefractFolderTip", "Import everything the game has under this folder from Prism."),
					Refraction::Icon(),
					FUIAction(FExecuteAction::CreateLambda([Folder]() { Refraction::ShowFolderPrompt(Folder); })));
			}));
		}
	}
};

IMPLEMENT_MODULE(FRefractionModule, Refraction)

#undef LOCTEXT_NAMESPACE
