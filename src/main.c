#include <PalmOS.h>
#include <NotifyMgr.h>
#include <UIColor.h>
#include <VFSMgr.h>
#include "device_id.h"
#include "job.h"
#include "resource.h"

#define APP_CREATOR 'PSyn'
#define APP_STATE 1
#ifdef PALMSYNCTHING_EMULATOR_TEST
#define SETTINGS_PREF 101
#define IDENTITY_PREF 102
#else
#define SETTINGS_PREF 1
#define IDENTITY_PREF 2
#endif
#define PREF_VERSION 2
#define MAX_CARDS 4

typedef struct {
    Char address[22];
    Char folder[SYNC_FOLDER_MAX + 1];
    Char peer[81];
    Boolean bound;
    StorageBinding binding;
    UInt8 bindingScope[16];
} AppPrefs;

typedef struct {
    AppPrefs prefs;
    SyncIdentity identity;
    SyncSettings settings;
    SyncJob *job;
    Char status[152];
    Char report[224];
    Char peerName[64];
    Char lastFile[STORAGE_PATH_MAX + 1];
    Boolean completed, redraw, devicesTab;
    UInt32 paintTick;
    Char cardLabels[MAX_CARDS][24];
    Char *cardChoices[MAX_CARDS];
    UInt16 cardRefs[MAX_CARDS];
    UInt16 cardCount;
} App;

static void *Object(UInt16 id)
{
    FormType *form = FrmGetActiveForm();
    return FrmGetObjectPtr(form, FrmGetObjectIndex(form, id));
}

static void Copy(Char *dest, const Char *src, UInt16 size)
{
    if (src == NULL) src = "";
    StrNCopy(dest, src, (Int16)(size - 1));
    dest[size - 1] = 0;
}

static void SetField(UInt16 id, const Char *value)
{
    FieldType *field = Object(id);
    UInt16 len = StrLen(value) + 1;
    MemHandle handle = MemHandleNew(len);
    if (handle == NULL) return;
    MemMove(MemHandleLock(handle), value, len);
    MemHandleUnlock(handle);
    FldFreeMemory(field);
    FldSetTextHandle(field, handle);
    FldDrawField(field);
}

static void SetStatus(App *app, const Char *message)
{
    Copy(app->status, message, sizeof(app->status));
    app->redraw = true;
}

static void ShowDeviceId(UInt16 field, const UInt8 *digest)
{
    Char display[DEVICE_ID_TEXT_SIZE];
    device_id_format(digest, display);
    display[23] = '\n';
    display[47] = '\n';
    SetField(field, display);
}

static void ShowIdentity(App *app)
{
    if (app->identity.certificateLength)
        ShowDeviceId(DeviceField, app->identity.fingerprint);
}

static void SavePrefs(const App *app)
{
    PrefSetAppPreferences(APP_CREATOR, SETTINGS_PREF, PREF_VERSION,
                          &app->prefs, sizeof(app->prefs), true);
}

static void ReadFields(App *app)
{
    Copy(app->prefs.address, FldGetTextPtr(Object(AddressField)), sizeof(app->prefs.address));
    Copy(app->prefs.folder, FldGetTextPtr(Object(FolderField)), sizeof(app->prefs.folder));
    Copy(app->prefs.peer, FldGetTextPtr(Object(PeerField)), sizeof(app->prefs.peer));
}

static const Char *LoadSettings(App *app)
{
    if (!sync_parse_address(app->prefs.address, &app->settings.address, &app->settings.port))
        return "Enter an IPv4 address in Options > Settings.";
    if (!device_id_parse(app->prefs.peer, app->settings.peer) ||
        MemCmp(app->settings.peer, app->identity.fingerprint, 32) == 0)
        return "Enter the desktop Device ID in Settings.";
    if (!app->prefs.folder[0])
        return "Enter the shared Folder ID in Settings.";
    Copy(app->settings.folder, app->prefs.folder, sizeof(app->settings.folder));
    return NULL;
}

static void ShowNotice(const Char *message)
{
    FrmCustomAlert(SetupAlert, message, "", "");
}

static void BindingScope(App *app, UInt8 digest[32])
{
    Sha256 scope;
    sha256_init(&scope);
    sha256_update(&scope, app->identity.fingerprint, sizeof(app->identity.fingerprint));
    sha256_update(&scope, app->settings.peer, sizeof(app->settings.peer));
    sha256_update(&scope, app->settings.folder, StrLen(app->settings.folder));
    sha256_final(&scope, digest);
}

static void ShowCards(App *app)
{
    app->cardCount = storage_list_cards(app->cardRefs, MAX_CARDS);
    if (app->cardCount > MAX_CARDS) app->cardCount = MAX_CARDS;
    for (UInt16 i = 0; i < app->cardCount; ++i) {
        app->cardChoices[i] = app->cardLabels[i];
        Copy(app->cardLabels[i], "SD card", sizeof(app->cardLabels[i]));
        storage_card_label(app->cardRefs[i], app->cardLabels[i], sizeof(app->cardLabels[i]));
    }
    LstSetListChoices(Object(CardList), app->cardChoices, app->cardCount);
    LstSetSelection(Object(CardList), noListSelection);
    CtlSetLabel(Object(CardTrigger), app->prefs.bound ? "Saved card" :
                (app->cardCount ? "Choose card" : "No card"));
}

static Boolean EnsureIdentity(App *app)
{
    if (app->identity.certificateLength) return true;
    const Char *message = sync_generate_identity(&app->identity);
    if (message) {
        ShowNotice(message);
        return false;
    }

    PrefSetAppPreferences(APP_CREATOR, IDENTITY_PREF, PREF_VERSION,
        &app->identity, sizeof(app->identity), false);
    ShowIdentity(app);
    return true;
}

static void ChooseCard(App *app, Int16 item)
{
    if (item < 0 || (UInt16)item >= app->cardCount) return;
    ReadFields(app);
    SavePrefs(app);
    const Char *message = LoadSettings(app);
    if (message) {
        ShowNotice(message);
        return;
    }
    if (!EnsureIdentity(app)) return;
    if (MemCmp(app->settings.peer, app->identity.fingerprint, 32) == 0) {
        ShowNotice("Enter the desktop Device ID.");
        return;
    }
    UInt8 scope[32];
    BindingScope(app, scope);
    StorageResult result = storage_bind(app->cardRefs[item], scope, &app->prefs.binding);
    if (result != storageOk) {
        ShowNotice(storage_error_text(result));
        return;
    }
    app->prefs.bound = true;
    MemMove(app->prefs.bindingScope, scope, sizeof(app->prefs.bindingScope));
    SavePrefs(app);
    CtlSetLabel(Object(CardTrigger), app->cardLabels[item]);
}

static void TextLine(const Char *text, Coord x, Coord y, Coord width, FontID font)
{
    FntSetFont(font);
    WinDrawTruncChars(text, StrLen(text), x, y, width);
}

static UInt16 Ratio(UInt32 count, UInt32 total, UInt16 scale)
{
    if (!total || count >= total) return scale;
    return (UInt16)(((uint64_t)count * scale) / total);
}

static void DrawBar(Coord y, UInt16 percent, Boolean waiting, UInt32 tick)
{
    RectangleType bar = {{5, y}, {150, 9}};
    RectangleType fill = {{7, y + 2}, {0, 5}};
    WinSetForeColor(UIColorGetTableEntryIndex(UIObjectFrame));
    WinDrawRectangleFrame(simpleFrame, &bar);
    WinSetForeColor(UIColorGetTableEntryIndex(UIObjectSelectedFill));
    if (waiting) {
        fill.extent.x = 20;
        fill.topLeft.x += (Coord)((tick / 4) % 127);
    } else {
        fill.extent.x = (Coord)(146U * percent / 100U);
    }
    if (fill.extent.x) WinDrawRectangle(&fill, 0);
}

static void DrawConnectionState(Boolean connected, Boolean connecting)
{
    const Coord x = 145, y = 43;
    RectangleType badge = {{x, y}, {8, 8}};

    WinSetForeColor(UIColorGetTableEntryIndex(connected ? UIObjectSelectedFill : UIObjectFrame));
    WinDrawRectangleFrame(simpleFrame, &badge);
    if (connected) {
        WinDrawLine(x + 1, y + 4, x + 3, y + 6);
        WinDrawLine(x + 3, y + 6, x + 6, y + 2);
    } else if (connecting) {
        WinDrawPixel(x + 1, y + 4);
        WinDrawPixel(x + 3, y + 4);
        WinDrawPixel(x + 5, y + 4);
    } else {
        WinDrawLine(x + 2, y + 2, x + 5, y + 5);
        WinDrawLine(x + 5, y + 2, x + 2, y + 5);
    }
}

static void DrawDevices(const App *app, const SyncProgress *progress)
{
    UInt8 digest[32];
    if (!device_id_parse(app->prefs.peer, digest)) {
        TextLine("No paired devices", 5, 42, 150, boldFont);
        TextLine("Add a peer in Options > Settings.", 5, 58, 150, stdFont);
        return;
    }
    const Char *name = app->peerName[0] ? app->peerName : "Syncthing peer";
    if (progress->peerName && progress->peerName[0]) name = progress->peerName;
    TextLine(name, 5, 41, 133, boldFont);
    DrawConnectionState(progress->authenticated, app->job != NULL);
    TextLine(app->prefs.address, 5, 55, 150, stdFont);

    Char id[DEVICE_ID_TEXT_SIZE];
    device_id_format(digest, id);
    id[23] = id[47] = '\0';
    TextLine(id,      5, 73, 150, stdFont);
    TextLine(id + 24, 5, 84, 150, stdFont);
    TextLine(id + 48, 5, 95, 150, stdFont);
}

static void DrawDashboard(App *app)
{
    FormType *form = FrmGetActiveForm();
    if (!form || FrmGetFormId(form) != MainForm ||
        WinGetActiveWindow() != FrmGetWindowHandle(form)) {
        app->redraw = true;
        return;
    }
    UInt32 now = TimGetTicks();
    SyncProgress progress = {0};
    if (app->job) sync_progress(app->job, &progress);
    app->paintTick = now;
    app->redraw = false;

    RectangleType content = {{3, 33}, {154, 106}};
    Boolean locked = WinScreenLock(winLockCopy) != NULL;
    WinPushDrawState();
    WinSetBackColor(UIColorGetTableEntryIndex(UIFormFill));
    WinSetTextColor(UIColorGetTableEntryIndex(UIFieldText));
    WinEraseRectangle(&content, 0);
    if (app->devicesTab) {
        DrawDevices(app, &progress);
        goto done;
    }

    TextLine("Sync progress", 5, 42, 82, boldFont);
    if (app->prefs.folder[0]) TextLine(app->prefs.folder, 93, 42, 62, stdFont);

    UInt16 percent = app->completed ? 100 : 0;
    Char text[72];
    if (app->job && progress.hasTotal) {
        if (progress.total) {
            uint64_t units = (uint64_t)progress.checked * 100;
            if (progress.transferring && progress.fileSize)
                units += Ratio(progress.fileBytes, progress.fileSize, 100);
            percent = (UInt16)(units / progress.total);
        } else {
            percent = 100;
        }
        StrPrintF(text, "%lu of %lu entries", progress.checked, progress.total);
    } else if (app->completed) {
        StrCopy(text, "100% complete");
    } else {
        StrCopy(text, app->job ? "Preparing sync" : "Ready to sync");
    }
    TextLine(text, 5, 58, 150, stdFont);
    DrawBar(73, percent, app->job && !progress.hasTotal, now);

    const Char *status = app->status;
    const Char *newline = StrChr(status, '\n');
    if (!app->job && newline && !app->completed) status = newline + 1;
    const Char *end = StrChr(status, '\n');
    FntSetFont(stdFont);
    WinDrawTruncChars(status, end ? (Int16)(end - status) : (Int16)StrLen(status),
                      5, 92, 150);

    if (progress.file && *progress.file) {
        TextLine(progress.file, 5, 108, 149, boldFont);
        if (progress.transferring) {
            UInt16 filePercent = progress.fileSize ?
                Ratio(progress.fileBytes, progress.fileSize, 100) : 100;
            if (progress.fileSize < 1024) {
                StrPrintF(text, "%lu / %lu bytes  (%u%%)",
                    progress.fileBytes, progress.fileSize, filePercent);
            } else {
                StrPrintF(text, "%lu / %lu KiB  (%u%%)",
                    progress.fileBytes / 1024, (progress.fileSize + 1023) / 1024, filePercent);
            }
            TextLine(text, 5, 123, 150, stdFont);
        } else {
            TextLine("Checking the SD copy", 5, 123, 150, stdFont);
        }
    } else {
        const Char *recent = progress.lastDownloaded && progress.lastDownloaded[0] ?
            progress.lastDownloaded : app->lastFile;
        if (*recent) {
            if (app->completed && newline)
                TextLine(newline + 1, 5, 108, 150, stdFont);
            TextLine("Last:", 5, 123, 28, stdFont);
            TextLine(recent, 29, 123, 126, stdFont);
        } else if (newline && status != newline + 1) {
            TextLine(newline + 1, 5, 108, 150, stdFont);
        }
    }
done:
    WinPopDrawState();
    if (locked) WinScreenUnlock();
}

static void UpdateControls(App *app)
{
    FormType *form = FrmGetActiveForm();
    UInt16 sync = FrmGetObjectIndex(form, SyncButton);
    CtlSetEnabled(Object(SyncButton), app->job == NULL);
    UInt16 stop = FrmGetObjectIndex(form, StopButton);
    UInt16 details = FrmGetObjectIndex(form, DetailsButton);
    if (app->devicesTab) {
        FrmHideObject(form, sync);
        FrmHideObject(form, stop);
        FrmHideObject(form, details);
    } else if (app->job) {
        FrmShowObject(form, sync);
        FrmHideObject(form, details);
        FrmShowObject(form, stop);
    } else {
        FrmShowObject(form, sync);
        FrmHideObject(form, stop);
        if (app->report[0]) FrmShowObject(form, details);
        else FrmHideObject(form, details);
    }
}

static void BeginSync(App *app)
{
    if (app->job) return;
    app->completed = false;
    const Char *message = LoadSettings(app);
    if (message) {
        SetStatus(app, message);
        return;
    }
    if (!app->identity.certificateLength || !app->prefs.bound) {
        SetStatus(app, "Set up this Palm and SD card in Settings.");
        return;
    }
    UInt8 scope[32];
    BindingScope(app, scope);
    if (MemCmp(app->prefs.bindingScope, scope, sizeof(app->prefs.bindingScope)) != 0) {
        SetStatus(app, "Choose the SD card again in Settings.");
        return;
    }
    app->settings.binding = app->prefs.binding;
    app->job = sync_start(&app->settings, &app->identity, &message);
    if (!app->job) {
        SetStatus(app, message);
        return;
    }
    app->report[0] = 0;
    app->lastFile[0] = 0;
    SetStatus(app, "Connecting...");
    UpdateControls(app);
}

static Boolean MainEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent:
    case frmUpdateEvent:
        FrmSetControlGroupSelection(FrmGetActiveForm(), 1,
            app->devicesTab ? DevicesTab : SyncTab);
        FrmDrawForm(FrmGetActiveForm());
        UpdateControls(app);
        DrawDashboard(app);
        return true;
    case menuEvent:
        if (event->data.menu.itemID != SettingsMenuItem) return false;
        if (app->job) {
            ShowNotice("Stop sync before changing settings.");
        } else {
            FrmGotoForm(SettingsForm);
        }
        return true;
    case ctlSelectEvent:
        switch (event->data.ctlSelect.controlID) {
        case SyncTab:
        case DevicesTab:
            app->devicesTab = event->data.ctlSelect.controlID == DevicesTab;
            UpdateControls(app);
            DrawDashboard(app);
            return true;
        case SyncButton:
            BeginSync(app);
            return true;
        case StopButton:
            if (app->job) sync_stop(app->job);
            return true;
        case DetailsButton:
            if (app->report[0]) FrmCustomAlert(ReportAlert, app->report, "", "");
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static Boolean SettingsEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent: {
        FrmDrawForm(FrmGetActiveForm());
        SetField(AddressField, app->prefs.address);
        SetField(FolderField, app->prefs.folder);
        UInt8 peer[32];
        if (device_id_parse(app->prefs.peer, peer)) ShowDeviceId(PeerField, peer);
        else SetField(PeerField, app->prefs.peer);
        ShowIdentity(app);
        ShowCards(app);
        return true;
    }
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        ShowCards(app);
        return true;
    case popSelectEvent:
        if (event->data.popSelect.controlID != CardTrigger) return false;
        ChooseCard(app, event->data.popSelect.selection);
        return true;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == SettingsDoneButton) {
            ReadFields(app);
            SavePrefs(app);
            app->peerName[0] = 0;
            app->lastFile[0] = 0;
            app->report[0] = 0;
            app->completed = false;
            SetStatus(app, "Tap Sync Now when ready.");
            FrmGotoForm(MainForm);
            return true;
        }
        if (event->data.ctlSelect.controlID == IdentityButton) {
            if (EnsureIdentity(app)) ShowNotice("Add My Device ID to Syncthing.");
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static Boolean FormEvent(EventPtr event)
{
    UInt32 state;
    if (FtrGet(APP_CREATOR, APP_STATE, &state) != errNone) return false;
    App *app = (App *)state;
    return FrmGetActiveFormID() == SettingsForm ?
        SettingsEvent(app, event) : MainEvent(app, event);
}

static Err CardNotify(SysNotifyParamType *event)
{
    App *app = event->userDataP;
    if (app->job && event->notifyType == sysNotifyVolumeUnmountedEvent)
        sync_card_removed(app->job, (UInt16)(UInt32)event->notifyDetailsP);
    EventType update;
    MemSet(&update, sizeof(update), 0);
    update.eType = frmUpdateEvent;
    update.data.frmUpdate.formID = FrmGetActiveFormID();
    EvtAddEventToQueue(&update);
    return errNone;
}

static void EventLoop(App *app)
{
    EventType event;
    do {
        UInt16 error = errNone;
#ifdef PALMSYNCTHING_BENCHMARK
        UInt32 waitStarted = app->job ? TimGetTicks() : 0;
#endif
        EvtGetEvent(&event, sync_event_timeout(app->job));
#ifdef PALMSYNCTHING_BENCHMARK
        if (app->job) sync_benchmark_event_wait(app->job, TimGetTicks() - waitStarted);
#endif
        if (event.eType == appStopEvent) break;
        if (!SysHandleEvent(&event) && !MenuHandleEvent(0, &event, &error)) {
            if (event.eType == frmLoadEvent) {
                FormType *form = FrmInitForm(event.data.frmLoad.formID);
                if (form) {
                    FrmSetActiveForm(form);
                    FrmSetEventHandler(form, FormEvent);
                }
            } else {
                FrmDispatchEvent(&event);
            }
        }
        if (app->job) {
            Char status[152];
            EvtResetAutoOffTimer();
            Boolean running = sync_step(app->job);
            sync_status(app->job, status);
            if (StrCompare(status, app->status) != 0) SetStatus(app, status);
            if (!running) {
#ifdef PALMSYNCTHING_BENCHMARK
                sync_benchmark_save(app->job);
#endif
                SyncProgress progress;
                sync_progress(app->job, &progress);
                Copy(app->peerName, progress.peerName, sizeof(app->peerName));
                Copy(app->lastFile, progress.lastDownloaded, sizeof(app->lastFile));
                app->completed = progress.completed;
                if (!sync_report(app->job, app->report)) app->report[0] = 0;
                sync_free(app->job);
                app->job = NULL;
                if (FrmGetActiveFormID() == MainForm) UpdateControls(app);
                app->redraw = true;
            }
        }
        if (app->redraw || (app->job &&
            TimGetTicks() - app->paintTick >= SysTicksPerSecond() / 6))
            DrawDashboard(app);
    } while (true);
}

UInt32 PilotMain(UInt16 command, void *commandPBP, UInt16 launchFlags)
{
    (void)commandPBP;
    (void)launchFlags;
    if (command != sysAppLaunchCmdNormalLaunch) return errNone;
    UInt32 version;
    if (FtrGet(sysFtrCreator, sysFtrNumROMVersion, &version) != errNone ||
        version < sysMakeROMVersion(5, 0, 0, sysROMStageRelease, 0))
        return sysErrRomIncompatible;
    if (FtrGet(sysFileCVFSMgr, vfsFtrIDVersion, &version) != errNone)
        return sysErrRomIncompatible;

    App *app = MemPtrNew(sizeof(*app));
    if (!app) return memErrNotEnoughSpace;
    MemSet(app, sizeof(*app), 0);
    UInt16 size = sizeof(app->prefs);
    if (PrefGetAppPreferences(APP_CREATOR, SETTINGS_PREF, &app->prefs, &size, true)
            != PREF_VERSION || size != sizeof(app->prefs))
        MemSet(&app->prefs, sizeof(app->prefs), 0);
    size = sizeof(app->identity);
    if (PrefGetAppPreferences(APP_CREATOR, IDENTITY_PREF, &app->identity, &size, false)
            != PREF_VERSION || size != sizeof(app->identity) ||
        app->identity.certificateLength > sizeof(app->identity.certificate) ||
        app->identity.privateKeyLength > sizeof(app->identity.privateKey) ||
        !app->identity.privateKeyLength)
        MemSet(&app->identity, sizeof(app->identity), 0);

    UInt16 cardNo;
    LocalID db;
    Boolean unmount = false, mount = false;
    if (SysCurAppDatabase(&cardNo, &db) == errNone) {
        unmount = SysNotifyRegister(cardNo, db, sysNotifyVolumeUnmountedEvent,
            CardNotify, sysNotifyNormalPriority, app) == errNone;
        mount = SysNotifyRegister(cardNo, db, sysNotifyVolumeMountedEvent,
            CardNotify, sysNotifyNormalPriority, app) == errNone;
    }
    if (FtrSet(APP_CREATOR, APP_STATE, (UInt32)app) == errNone) {
        SetStatus(app, app->prefs.peer[0] ? "Tap Sync Now when ready." :
            "Open Options > Settings to get started.");
        FrmGotoForm(MainForm);
        EventLoop(app);
        if (FrmGetActiveFormID() == SettingsForm) {
            ReadFields(app);
            SavePrefs(app);
        }
        if (app->job) sync_free(app->job);
        FrmCloseAllForms();
        FtrUnregister(APP_CREATOR, APP_STATE);
    }
    if (mount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeMountedEvent, sysNotifyNormalPriority);
    if (unmount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeUnmountedEvent, sysNotifyNormalPriority);
    MemSet(&app->identity, sizeof(app->identity), 0);
    MemPtrFree(app);
    return errNone;
}
