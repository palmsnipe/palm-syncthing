#include <PalmOS.h>
#include <Chars.h>
#include <NotifyMgr.h>
#include <PceNativeCall.h>
#include <UIColor.h>
#include <VFSMgr.h>
#include "device_id.h"
#include "discovery.h"
#include "job.h"
#include "bep.h"
#include "resource.h"
#include "qr_armlet.h"

#include "app.h"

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

static void SaveNames(App *app)
{
    PrefSetAppPreferences(APP_CREATOR, NAMES_PREF, NAMES_PREF_VERSION,
        &app->names, sizeof(app->names), true);
}

static const Char *PeerName(const App *app, UInt16 peer)
{
    return app->names.peers[peer].alias[0] ? app->names.peers[peer].alias :
        app->names.peers[peer].learned;
}

static void SaveFolderLabels(App *app)
{
    for (UInt16 i = 0; i < app->prefs.count; ++i)
        MemMove(app->folderLabels[i].scope, app->prefs.folders[i].saved.bindingScope,
                sizeof(app->folderLabels[i].scope));
    PrefSetAppPreferences(APP_CREATOR, FOLDER_LABELS_PREF, FOLDER_LABELS_PREF_VERSION,
                          app->folderLabels, sizeof(app->folderLabels), true);
}

static void NotePeerConnection(App *app, UInt16 peer, SyncJob *job)
{
    SyncProgress progress;
    sync_progress(job, &progress);
    app->peerLastConnected[peer] = TimGetSeconds();
    if (progress.labelsChanged) SaveFolderLabels(app);
    if (progress.peerName[0] &&
        StrCompare(progress.peerName, app->names.peers[peer].learned) != 0) {
        Copy(app->names.peers[peer].learned, progress.peerName,
             sizeof(app->names.peers[peer].learned));
        SaveNames(app);
        if (app->tab == DevicesTab && FrmGetActiveFormID() == MainForm)
            FrmUpdateForm(MainForm, frmRedrawUpdateCode);
    }
    app->redraw = true;
}

static MemHandle FieldText(const Char *value)
{
    UInt16 len = StrLen(value) + 1;
    MemHandle handle = MemHandleNew(len);
    if (handle == NULL) return NULL;
    Char *text = MemHandleLock(handle);
    if (!text) {
        MemHandleFree(handle);
        return NULL;
    }
    MemMove(text, value, len);
    MemHandleUnlock(handle);
    return handle;
}

static void SetFieldText(UInt16 id, MemHandle handle)
{
    FieldType *field = Object(id);
    FldFreeMemory(field);
    FldSetTextHandle(field, handle);
    FldDrawField(field);
}

static void SetField(UInt16 id, const Char *value)
{
    MemHandle handle = FieldText(value);
    if (handle) SetFieldText(id, handle);
}

static void SetStatus(App *app, const Char *message)
{
    Copy(app->status, message, sizeof(app->status));
    app->redraw = true;
}

static void FormatDeviceField(const App *app, const UInt8 *digest, Char display[DEVICE_ID_TEXT_SIZE])
{
    BEP_CALL(app, device_id_format)(digest, display);
    display[23] = '\n';
    display[47] = '\n';
}

static void __attribute__((noinline)) ShowDeviceId(const App *app, UInt16 field, const UInt8 *digest)
{
    Char display[DEVICE_ID_TEXT_SIZE];
    FormatDeviceField(app, digest, display);
    SetField(field, display);
}

static void ShowIdentity(App *app)
{
    if (app->identity.certificateLength)
        ShowDeviceId(app, DeviceField, app->identity.fingerprint);
}

static void SavePrefs(const App *app)
{
    PrefSetAppPreferences(APP_CREATOR, SETTINGS_PREF, PREF_VERSION,
                          &app->prefs, sizeof(app->prefs), true);
}

static void LoadPrefs(App *app)
{
    UInt16 size = sizeof(app->prefs);
    Int16 version = PrefGetAppPreferences(APP_CREATOR, SETTINGS_PREF, &app->prefs, &size, true);
    if (version != PREF_VERSION || size != sizeof(app->prefs) ||
        app->prefs.count > SYNC_MAX_FOLDERS || app->prefs.peerCount > MAX_PEERS) {
        MemSet(&app->prefs, sizeof(app->prefs), 0);
        return;
    }
    size = sizeof(app->folderLabels);
    Boolean labelsValid = PrefGetAppPreferences(APP_CREATOR, FOLDER_LABELS_PREF,
        app->folderLabels, &size, true) == FOLDER_LABELS_PREF_VERSION &&
        size == sizeof(app->folderLabels);
    for (UInt16 i = 0; i < app->prefs.count; ++i) {
        FolderLabel *label = &app->folderLabels[i];
        if (!labelsValid || MemCmp(label->scope, app->prefs.folders[i].saved.bindingScope,
                                   sizeof(label->scope)) != 0)
            label->name[0] = 0;
        label->name[BEP_FOLDER_LABEL_MAX] = 0;
        if (app->prefs.folderOptions[i].direction > SYNC_SEND_RECEIVE)
            app->prefs.folderOptions[i].direction = SYNC_RECEIVE_ONLY;
    }
}

static const Char *LoadPeer(const App *app, UInt16 index, SyncSettings *settings)
{
    if (index >= app->prefs.peerCount) return "Choose a source device in Folders.";
    const PairedPeer *peer = &app->prefs.peers[index];
    uint32_t address;
    uint16_t port;
    if (!BEP_CALL(app, peer_parse_address)(peer->address, &address, &port))
        return "Set an IPv4 address for this device.";
    if (MemCmp(peer->id, app->identity.fingerprint, 32) == 0)
        return "Choose a different device.";
    settings->code = app->code;
    settings->address = address;
    settings->port = port;
    MemMove(settings->peer, peer->id, sizeof(settings->peer));
    settings->deviceName = app->names.local;
    settings->qualifiedRandomOnly = app->scheduledRun && app->schedule.qualifiedRandomOnly;
    return NULL;
}

static void ClosePresence(App *app)
{
    if (app->presence) sync_free(app->presence);
    app->presence = NULL;
    app->presenceConnected = false;
    app->liveCount = 0;
    app->redraw = true;
}

static void __attribute__((noinline)) RetryPresence(App *app)
{
    app->presenceWait = false;
    app->presenceError[0] = 0;
    app->redraw = true;
}

static void HistoryBegin(App *app)
{
    MemSet(&app->historyRun, sizeof(app->historyRun), 0);
    app->historyRun.started = TimGetSeconds();
    app->historyRun.ticksPerSecond = SysTicksPerSecond();
    app->historyRun.scheduled = app->scheduledRun;
    app->historyTick = TimGetTicks();
    app->historyPhase = syncPhaseConnect;
}

static void HistoryPhase(App *app, SyncPhase phase)
{
    if (!app->historyRun.started || phase == app->historyPhase) return;
    UInt32 now = TimGetTicks();
    app->historyRun.ticks[app->historyPhase] += now - app->historyTick;
    app->historyTick = now;
    app->historyPhase = phase;
}

static void HistoryFinish(App *app, SyncResult result)
{
    HistoryPhase(app, syncPhaseCount);
    BEP_CALL(app, activity_finish)(app, result);
}

static void PresenceFailed(App *app)
{
    ClosePresence(app);
    app->presenceWait = true;
    app->presenceSince = TimGetSeconds();
}

static void BeginSync(App *app, Int16 folder, Boolean automatic);
static void UpdateControls(App *app);

static void StepPresence(App *app, Boolean mayOpen)
{
    if (!app->presencePeer || app->job) return;
    if (!app->presence) {
        if (!mayOpen || FrmGetActiveFormID() != MainForm) return;
        UInt32 now = TimGetSeconds();
        if (app->presenceWait && now >= app->presenceSince &&
            now - app->presenceSince < 30UL) return;
        if (!app->autoSyncPaused) {
            app->cardMounted = false;
            BeginSync(app, noListSelection, true);
            if (app->job) {
                UpdateControls(app);
                return;
            }
        }
        UInt16 index = app->presencePeer - 1;
        const Char *error = app->identity.certificateLength ?
            LoadPeer(app, index, &app->presenceSettings) : "Create My Device ID in Settings.";
        if (!error)
            app->presence = sync_presence_start(&app->presenceSettings, &app->identity, &error);
        if (!app->presence) {
            Copy(app->presenceError, error, sizeof(app->presenceError));
            PresenceFailed(app);
            return;
        }
        RetryPresence(app);
    }
    if (!sync_step(app->presence)) {
        sync_status(app->presence, app->presenceError);
        PresenceFailed(app);
        return;
    }
    if (!app->presenceConnected && sync_peer_connected(app->presence)) {
        app->presenceConnected = true;
        NotePeerConnection(app, app->presencePeer - 1, app->presence);
    }
}

static void ShowNotice(const Char *message)
{
    FrmCustomAlert(SetupAlert, message, "", "");
}

static Boolean FillPeer(const App *app, const Char *address, const UInt8 digest[32])
{
    Char display[DEVICE_ID_TEXT_SIZE];
    FormatDeviceField(app, digest, display);
    MemHandle addressText = FieldText(address);
    MemHandle peerText = FieldText(display);
    if (!addressText || !peerText) {
        if (addressText) MemHandleFree(addressText);
        if (peerText) MemHandleFree(peerText);
        ShowNotice("Not enough memory to fill peer settings.");
        return false;
    }
    FrmSetFocus(FrmGetActiveForm(), noFocus);
    SetFieldText(AddressField, addressText);
    SetFieldText(PeerField, peerText);
    return true;
}

static const Char *ReadPeerFile(const App *app, Char text[PEER_FILE_MAX + 1])
{
    UInt16 cards[MAX_CARDS];
    UInt16 count = SD_CALL(app, storage_list_cards)(cards, MAX_CARDS);
    Boolean found = false;
    for (UInt16 i = 0; i < count; ++i) {
        FileRef file;
        Err err = VFSFileOpen(cards[i], PEER_FILE, vfsModeRead, &file);
        if (err == vfsErrFileNotFound) continue;
        if (err != errNone) return "Could not open PALMSYNC.TXT.";
        if (found) {
            VFSFileClose(file);
            return "Use only one SD card with PALMSYNC.TXT.";
        }

        UInt32 size = 0, received = 0, attributes = 0;
        err = VFSFileGetAttributes(file, &attributes);
        if (err == errNone) err = VFSFileSize(file, &size);
        Boolean valid = size > 0 && size <= PEER_FILE_MAX &&
                        !(attributes & (vfsFileAttrDirectory | vfsFileAttrLink));
        if (err == errNone && valid)
            err = VFSFileRead(file, size, text, &received);
        Err closed = VFSFileClose(file);
        if ((err != errNone && err != vfsErrFileEOF) || closed != errNone)
            return "Could not read PALMSYNC.TXT.";
        if (!valid || received != size) return "Invalid PALMSYNC.TXT file.";
        for (UInt16 j = 0; j < size; ++j)
            if (!text[j]) return "Invalid PALMSYNC.TXT file.";
        text[size] = 0;
        found = true;
    }
    return found ? NULL : "Put PALMSYNC.TXT at the top of a FAT SD card.";
}

/* Accept both Unix and Windows line endings. */
static Char *NextPeerLine(Char *line)
{
    Char *end = StrChr(line, '\n');
    if (!end) return line + StrLen(line);

    *end = 0;
    if (end > line && end[-1] == '\r') end[-1] = 0;
    return end + 1;
}

static void ImportPeer(App *app)
{
    Char text[PEER_FILE_MAX + 1];
    const Char *error = ReadPeerFile(app, text);
    if (error) {
        ShowNotice(error);
        return;
    }

    Char *address = NextPeerLine(text);
    Char *peer = NextPeerLine(address);
    Char *tail = NextPeerLine(peer);
    if (StrCompare(text, PEER_FILE_HEADER) != 0 || *tail) {
        ShowNotice("Invalid PALMSYNC.TXT file.");
        return;
    }
    uint32_t ip;
    uint16_t port;
    UInt8 digest[32];
    if (StrLen(address) >= PEER_ADDRESS_SIZE ||
        !BEP_CALL(app, peer_parse_address)(address, &ip, &port)) {
        ShowNotice("PALMSYNC.TXT needs an IPv4 address and optional port.");
        return;
    }
    if (!BEP_CALL(app, device_id_parse)(peer, digest) ||
        MemCmp(digest, app->identity.fingerprint, 32) == 0) {
        ShowNotice("PALMSYNC.TXT needs the desktop's Device ID.");
        return;
    }

    FillPeer(app, address, digest);
}

static void BindingScope(const App *app, const Char *id, UInt8 digest[32])
{
    Sha256 scope;
    SD_CALL(app, sha256_init)(&scope);
    SD_CALL(app, sha256_update)(&scope, app->identity.fingerprint, sizeof(app->identity.fingerprint));
    SD_CALL(app, sha256_update)(&scope, app->settings.peer, sizeof(app->settings.peer));
    SD_CALL(app, sha256_update)(&scope, id, StrLen(id));
    SD_CALL(app, sha256_final)(&scope, digest);
}

static Boolean EnsureIdentity(App *app)
{
    if (app->identity.certificateLength) return true;
    const Char *message = sync_generate_identity(&app->identity);
    if (message) {
        ShowNotice(message);
        return false;
    }

    PrefSetAppPreferences(APP_CREATOR, IDENTITY_PREF, IDENTITY_PREF_VERSION,
        &app->identity, sizeof(app->identity), false);
    if (FrmGetActiveFormID() == SettingsForm) ShowIdentity(app);
    return true;
}

static Boolean SaveFolder(App *app)
{
    FolderPrefs *original = app->editingFolder >= 0 ?
        &app->prefs.folders[app->editingFolder] : NULL;
    FolderDestination folder;
    MemSet(&folder, sizeof(folder), 0);
    if (original) {
        folder = original->saved;
    } else {
        Copy(folder.id, FldGetTextPtr(Object(FolderField)), sizeof(folder.id));
        if (!folder.id[0]) {
            ShowNotice("Enter the Folder ID shown by Syncthing.");
            return false;
        }
    }
    for (UInt16 i = 0; i < app->prefs.count; ++i) {
        const FolderPrefs *other = &app->prefs.folders[i];
        if (other != original && other->peer == app->chosenPeer &&
            StrCompare(folder.id, other->saved.id) == 0) {
            ShowNotice("This device and Folder ID are already configured.");
            return false;
        }
    }
    const Char *destination = FldGetTextPtr(Object(DestinationField));
    if (destination && *destination == '/') ++destination;
    if (!SD_CALL(app, storage_destination_valid)(destination)) {
        ShowNotice("Pick or enter an SD folder path of up to 63 characters.");
        return false;
    }
    StrCopy(folder.destination, destination);
    const Char *message = LoadPeer(app, app->chosenPeer, &app->settings);
    if (message) {
        ShowNotice(message);
        return false;
    }
    if (!EnsureIdentity(app)) return false;
    if (MemCmp(app->settings.peer, app->identity.fingerprint, 32) == 0) {
        ShowNotice("Enter the desktop Device ID.");
        return false;
    }
    if (original && original->peer != app->chosenPeer && original->saved.bound &&
        StrCaselessCompare(original->saved.destination, folder.destination) == 0) {
        ShowNotice("Choose a new SD directory for a different source.");
        return false;
    }
    UInt8 scope[32];
    BindingScope(app, folder.id, scope);
    UInt16 volume = app->chosenCard;
    if (volume != vfsInvalidVolRef) {
        StorageResult result = SD_CALL(app, storage_bind)(volume, folder.destination, scope, false, &folder.binding);
        if (result == storageAdoptionRequired) {
            if (FrmCustomAlert(AdoptDestinationAlert, folder.destination, "", "") != 0) return false;
            result = app->chosenCard == volume ?
                SD_CALL(app, storage_bind)(volume, folder.destination, scope, true, &folder.binding) : storageNoCard;
        }
        if (result != storageOk) {
            ShowNotice(SD_CALL(app, storage_error_text)(result));
            return false;
        }
        folder.bound = true;
        MemMove(folder.bindingScope, scope, sizeof(folder.bindingScope));
    } else if (!original || !original->saved.bound ||
               StrCompare(original->saved.destination, folder.destination) != 0 ||
               MemCmp(original->saved.bindingScope, scope, sizeof(folder.bindingScope)) != 0) {
        ShowNotice("Choose the SD card for this destination.");
        return false;
    }

    Boolean bindingChanged = !original || !original->saved.bound ||
        StrCompare(original->saved.destination, folder.destination) != 0 ||
        MemCmp(&original->saved.binding, &folder.binding, sizeof(folder.binding)) != 0;
    if (original) {
        if (original->peer != app->chosenPeer)
            app->folderLabels[app->editingFolder].name[0] = 0;
        original->saved = folder;
        original->peer = app->chosenPeer;
        app->selectedFolder = app->editingFolder;
    } else {
        app->selectedFolder = app->prefs.count;
        FolderPrefs *added = &app->prefs.folders[app->prefs.count++];
        added->saved = folder;
        added->peer = app->chosenPeer;
        Char *label = app->folderLabels[app->selectedFolder].name;
        label[0] = 0;
        if (app->offeredPeer == app->chosenPeer && StrCompare(folder.id, app->offeredFolder.id) == 0)
            StrCopy(label, app->offeredFolder.label);
    }
    app->folderStatus[app->selectedFolder][0] = 0;
    app->folderReport[app->selectedFolder][0] = 0;
    FolderOptions *options = &app->prefs.folderOptions[app->selectedFolder];
    options->manualOnly = !CtlGetValue(Object(FolderAutoCheckbox));
    Int16 versioning = LstGetSelection(Object(VersionModeList));
    options->versioning = versioning >= 0 ? (UInt8)versioning : VERSIONING_OFF;
    Boolean wantsSend = CtlGetValue(Object(SendReceiveCheckbox));
    if (!wantsSend) options->direction = SYNC_RECEIVE_ONLY;
    else if (options->direction == SYNC_RECEIVE_ONLY || bindingChanged)
        options->direction = SYNC_PREVIEW;
    if (bindingChanged) options->lastSuccess = 0;
    if (app->presencePeer == (UInt16)(app->chosenPeer + 1))
        app->autoSyncWait = false;
    SavePrefs(app);
    SaveFolderLabels(app);
    return true;
}

static void TextLine(const Char *text, Coord x, Coord y, Coord width, FontID font)
{
    FntSetFont(font);
    WinDrawTruncChars(text, StrLen(text), x, y, width);
}

static UInt16 __attribute__((noinline)) Ratio(UInt32 count, UInt32 total, UInt16 scale)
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

static void PeerLabels(App *app, Boolean full)
{
    for (UInt16 i = 0; i < app->prefs.peerCount; ++i) {
        const PairedPeer *peer = &app->prefs.peers[i];
        Char id[DEVICE_ID_TEXT_SIZE];
        const Char *name = PeerName(app, i);
        if (!name[0]) {
            BEP_CALL(app, device_id_format)(peer->id, id);
            id[7] = 0;
        }
        if (full && !name[0])
            StrPrintF(app->peerLabels[i], "%s  %s", id, peer->address);
        else
            Copy(app->peerLabels[i], name[0] ? name : id,
                sizeof(app->peerLabels[i]));
        if (!full)
            app->peerLabels[i][FntWidthToOffset(app->peerLabels[i],
                StrLen(app->peerLabels[i]), 88, NULL, NULL)] = 0;
        app->peerChoices[i] = app->peerLabels[i];
    }
}

static const Char *FolderName(const App *app, UInt16 index)
{
    const Char *label = app->folderLabels[index].name;
    return *label ? label : app->prefs.folders[index].saved.id;
}

static void DrawDashboard(App *app)
{
    FormType *form = FrmGetActiveForm();
    if (!form || FrmGetFormId(form) != MainForm ||
        WinGetActiveWindow() != FrmGetWindowHandle(form)) {
        app->redraw = true;
        return;
    }
    SyncProgress progress;
    MemSet(&progress, sizeof(progress), 0);
    if (app->job) sync_progress(app->job, &progress);
    BEP_CALL(app, dashboard_draw)(app, &progress, TextLine, DrawBar, Ratio, FolderName);
}

static void ShowObject(FormType *form, UInt16 id, Boolean visible)
{
    UInt16 index = FrmGetObjectIndex(form, id);
    if (visible) FrmShowObject(form, index);
    else FrmHideObject(form, index);
}

static void UpdateControls(App *app)
{
    FormType *form = FrmGetActiveForm();
    Boolean folders = app->tab == FoldersTab;
    Boolean dashboard = app->tab == SyncTab;
    Boolean idle = !app->job;
    Boolean selected = app->selectedFolder >= 0;
    Boolean locked = WinScreenLock(winLockCopy) != NULL;
    /* Hide overlapping controls before drawing their replacements. */
    ShowObject(form, SyncButton, false);
    ShowObject(form, StopButton, false);
    ShowObject(form, DetailsButton, false);
    ShowObject(form, SyncFolderButton, false);
    ShowObject(form, SyncAllButton, false);
    ShowObject(form, FolderList, false);
    ShowObject(form, PairedList, false);
    ShowObject(form, AddPeerButton, false);
    ShowObject(form, EditPeerButton, false);
    ShowObject(form, ForgetPeerButton, false);
    ShowObject(form, PeerNameButton, false);
    ShowObject(form, AddFolderButton, false);
    ShowObject(form, EditFolderButton, false);
    ShowObject(form, FolderDetailsButton, false);
    ShowObject(form, VersionsButton, false);
    ShowObject(form, StayConnectedCheckbox, false);
    ShowObject(form, ResumeAutoButton, false);
    RectangleType content = {{3, 33}, {154, 124}};
    WinEraseRectangle(&content, 0);
    if (folders) {
        for (UInt16 i = 0; i < app->prefs.count; ++i) {
            const Char *name = FolderName(app, i);
            Copy(app->folderRows[i], name, sizeof(app->folderRows[i]));
            if (StrLen(name) >= sizeof(app->folderRows[i]))
                StrCopy(app->folderRows[i] + sizeof(app->folderRows[i]) - 4, "...");
            app->folderChoices[i] = app->folderRows[i];
        }
        ListType *list = Object(FolderList);
        LstSetListChoices(list, app->folderChoices, app->prefs.count);
        if (app->prefs.count) {
            LstSetSelection(list, app->selectedFolder);
            if (selected) LstMakeItemVisible(list, app->selectedFolder);
            ShowObject(form, FolderList, true);
        }
        ShowObject(form, AddFolderButton, idle);
        ShowObject(form, EditFolderButton, idle && selected);
        ShowObject(form, FolderDetailsButton, selected && app->folderStatus[app->selectedFolder][0]);
        ShowObject(form, VersionsButton, idle && selected);
        ShowObject(form, SyncFolderButton, idle && selected);
        ShowObject(form, SyncAllButton, idle && app->prefs.count > 0);
    } else if (app->tab == DevicesTab) {
        PeerLabels(app, true);
        ListType *list = Object(PairedList);
        LstSetListChoices(list, app->peerChoices, app->prefs.peerCount);
        LstSetSelection(list, app->selectedPeer);
        ShowObject(form, PairedList, app->prefs.peerCount != 0);
        ShowObject(form, AddPeerButton, idle);
        ShowObject(form, EditPeerButton, idle && app->selectedPeer >= 0);
        ShowObject(form, ForgetPeerButton, idle && app->selectedPeer >= 0);
        ShowObject(form, PeerNameButton, idle && app->selectedPeer >= 0);
        CtlSetValue(Object(StayConnectedCheckbox), SelectedPresence(app));
        ShowObject(form, StayConnectedCheckbox, idle && app->selectedPeer >= 0);
    } else if (dashboard) {
        ShowObject(form, SyncButton, idle);
        ShowObject(form, DetailsButton, idle && app->report[0] && !app->autoSyncPaused);
        ShowObject(form, ResumeAutoButton, idle && app->autoSyncPaused);
    }
    ShowObject(form, StopButton, !idle);
    if (locked) WinScreenUnlock();
}

static void RecordFolderResult(App *app, Boolean partial)
{
    Copy(app->folderStatus[app->activeFolder], app->status,
         sizeof(app->folderStatus[app->activeFolder]));
    Copy(app->folderReport[app->activeFolder], app->report,
         sizeof(app->folderReport[app->activeFolder]));
    if (!app->completed) ++app->batchFailed;
    else if (partial) ++app->batchPartial;
    else {
        ++app->batchDone;
        if (app->previewSync) return;
        app->prefs.folderOptions[app->activeFolder].lastSuccess = TimGetSeconds();
        SavePrefs(app);
    }
}

static void FinishBatch(App *app)
{
    if (!app->batch) return;
    Char status[152];
    if (app->stopped) {
        StrPrintF(status, "Sync stopped.\n%u of %u folders finished", app->batchDone, app->endFolder);
    } else if (app->foldersFinished) {
        if (app->batchPartial)
            StrPrintF(status, "%s finished.\n%u OK, %u partial, %u failed",
                app->autoSync ? "Auto sync" : "Sync All", app->batchDone,
                app->batchPartial, app->batchFailed);
        else
            StrPrintF(status, "%s finished.\n%u finished, %u failed",
                app->autoSync ? "Auto sync" : "Sync All", app->batchDone, app->batchFailed);
    } else {
        StrPrintF(status, "Sync All interrupted.\n%u finished, %u failed", app->batchDone, app->batchFailed);
    }
    app->completed = app->foldersFinished && !app->batchFailed && !app->batchPartial && !app->stopped;
    app->report[0] = 0;
    SetStatus(app, status);
    app->batch = false;
}

static void StartPeerGroup(App *app)
{
    HistoryPhase(app, syncPhaseConnect);
    while (app->nextFolder < app->endFolder) {
        app->activeFolder = app->order[app->nextFolder];
        app->activePeer = app->prefs.folders[app->activeFolder].peer;
        app->groupEnd = app->nextFolder + 1;
        while (app->groupEnd < app->endFolder &&
               app->prefs.folders[app->order[app->groupEnd]].peer == app->activePeer)
            ++app->groupEnd;
        const Char *message = LoadPeer(app, app->activePeer, &app->settings);
        if (!message) {
            for (UInt16 pos = app->nextFolder; pos < app->groupEnd; ++pos) {
                const FolderDestination *folder = &app->prefs.folders[app->order[pos]].saved;
                UInt8 scope[32];
                BindingScope(app, folder->id, scope);
                SyncFolder *entry = &app->queue[pos - app->nextFolder];
                entry->id = folder->id;
                entry->label = app->folderLabels[app->order[pos]].name;
                entry->versioning = app->prefs.folderOptions[app->order[pos]].versioning;
                entry->direction = app->prefs.folderOptions[app->order[pos]].direction;
                entry->destination = folder->destination;
                entry->binding = folder->bound &&
                    MemCmp(folder->bindingScope, scope, sizeof(folder->bindingScope)) == 0 ?
                    &folder->binding : NULL;
            }
            UInt16 count = app->groupEnd - app->nextFolder;
            if (count == 1 && !app->queue[0].binding)
                message = "Choose this folder's SD card in Folders.";
            else
                app->job = sync_start(&app->settings, &app->identity, app->queue, count, &message);
        }
        if (app->job) {
            if (app->autoSync)
                sync_keep_open(app->job, ++app->indexGeneration);
            else {
                for (UInt16 pos = app->nextFolder; pos < app->groupEnd; ++pos) {
                    if ((!app->previewSync && app->presencePeer == app->activePeer + 1) ||
                        app->queue[pos - app->nextFolder].direction == SYNC_SEND_RECEIVE) {
                        sync_enable_index(app->job, ++app->indexGeneration);
                        break;
                    }
                }
            }
            app->notedPeerConnection = false;
            SetStatus(app, "Connecting...");
            return;
        }
        app->completed = false;
        app->report[0] = 0;
        SetStatus(app, message);
        while (app->nextFolder < app->groupEnd) {
            app->activeFolder = app->order[app->nextFolder++];
            RecordFolderResult(app, false);
        }
    }
    app->foldersFinished = true;
    FinishBatch(app);
}

static Int16 LiveSlot(const App *app, UInt16 folder)
{
    for (UInt16 i = 0; i < app->liveCount; ++i)
        if (app->liveOrder[i] == folder) return i;
    return -1;
}

static Boolean ReusePresence(App *app)
{
    for (UInt16 i = 0; i < app->endFolder; ++i) {
        Int16 slot = LiveSlot(app, app->order[i]);
        if (slot < 0 || !sync_live_ready(app->presence, slot)) return false;
    }
    app->job = app->presence;
    app->presence = NULL;
    app->livePass = app->notedPeerConnection = true;
    app->activePeer = app->presencePeer - 1;
    app->activeFolder = app->order[0];
    app->groupEnd = app->endFolder;
    sync_live_run(app->job, LiveSlot(app, app->activeFolder), true, true);
    SetStatus(app, "Checking files...");
    return true;
}

static void BeginSync(App *app, Int16 folder, Boolean automatic)
{
    if (app->job) return;
    if (automatic && (!app->identity.certificateLength || !app->prefs.count)) return;
    if (!app->identity.certificateLength || !app->prefs.count) {
        SetStatus(app, app->identity.certificateLength ? "Add a shared Folder ID in Folders." :
            "Create My Device ID in Settings.");
        return;
    }
    app->stopped = app->foldersFinished = false;
    app->livePass = false;
    app->batchDone = app->batchFailed = app->nextFolder = app->endFolder = 0;
    app->batchPartial = 0;
    app->autoSync = automatic;
    app->previewSync = folder >= 0 && app->prefs.folderOptions[folder].direction == SYNC_PREVIEW;
    if (automatic) {
        UInt16 source = app->presencePeer - 1;
        for (UInt16 i = 0; i < app->prefs.count; ++i)
            if (app->prefs.folders[i].peer == source && app->prefs.folders[i].saved.bound &&
                !app->prefs.folderOptions[i].manualOnly &&
                app->prefs.folderOptions[i].direction != SYNC_PREVIEW)
                app->order[app->endFolder++] = i;
    } else if (folder >= 0) {
        app->order[app->endFolder++] = folder;
    } else {
        for (UInt16 peer = 0; peer <= app->prefs.peerCount; ++peer)
            for (UInt16 i = 0; i < app->prefs.count; ++i) {
                UInt16 source = app->prefs.folders[i].peer;
                if (app->prefs.folderOptions[i].direction != SYNC_PREVIEW &&
                    (!app->scheduledRun || (app->prefs.folders[i].saved.bound &&
                     !app->prefs.folderOptions[i].manualOnly && source < app->prefs.peerCount)) &&
                    (source == peer || (peer == app->prefs.peerCount && source > peer)))
                    app->order[app->endFolder++] = i;
            }
    }
    app->batch = app->endFolder > 1;
    if (!app->endFolder) {
        app->autoSync = false;
        if (!automatic) SetStatus(app, "Select a folder and tap Sync Folder to preview.");
        return;
    }
    app->completed = false;
    if (!app->previewSync) HistoryBegin(app);
    app->report[0] = 0;
    app->lastFile[0] = 0;
    if (automatic) {
        app->scanPending = 0;
        app->liveCount = app->endFolder;
        MemMove(app->liveOrder, app->order, app->endFolder * sizeof(app->order[0]));
    }
    if (!automatic) {
        if (!app->previewSync && ReusePresence(app)) return;
        ClosePresence(app);
        RetryPresence(app);
    }
    StartPeerGroup(app);
    if (!app->job) app->autoSync = false;
}

static void StepAutoSync(App *app)
{
    if (app->job || !app->presenceConnected || app->autoSyncPaused ||
        FrmGetActiveFormID() != MainForm ||
        WinGetActiveWindow() != FrmGetWindowHandle(FrmGetActiveForm())) return;
    UInt32 now = TimGetSeconds();
    if (app->autoSyncWait && (now < app->autoSyncSince ||
        now - app->autoSyncSince >= AUTO_SYNC_INTERVAL)) {
        app->scanPending = (1U << SYNC_MAX_FOLDERS) - 1;
        app->autoSyncSince = now;
        app->redraw = true;
    }
    Int16 slot = sync_live_folder(app->presence, app->scanPending);
    if (slot < 0) {
        app->scanPending = 0;
        return;
    }
    if (!sync_live_ready(app->presence, slot)) return;
    Boolean scan = (app->scanPending & (1U << slot)) != 0;
    app->scanPending &= ~(1U << slot);
    app->livePass = app->autoSync = true;
    app->job = app->presence;
    app->presence = NULL;
    sync_live_run(app->job, slot, scan, false);
    app->notedPeerConnection = true;
    app->activePeer = app->presencePeer - 1;
    app->activeFolder = app->order[0] = app->liveOrder[slot];
    app->nextFolder = app->batchDone = app->batchPartial = app->batchFailed = 0;
    app->groupEnd = app->endFolder = 1;
    app->batch = app->completed = app->stopped = false;
    app->previewSync = false;
    HistoryBegin(app);
    app->report[0] = app->lastFile[0] = 0;
    SetStatus(app, scan ? "Checking Palm files..." : "Applying peer changes...");
    UpdateControls(app);
}

static void StepSchedule(App *app)
{
    if (!app->scheduleDue || app->job || app->offersJob || app->discoveryListening ||
        FrmGetActiveFormID() != MainForm ||
        WinGetActiveWindow() != FrmGetWindowHandle(FrmGetActiveForm())) return;
    app->scheduleDue = false;
    if (!app->schedule.enabled) return;
    ClosePresence(app);
    app->scheduledRun = true;
    app->batchFailed = app->batchPartial = 0;
    app->stopped = false;
    BeginSync(app, noListSelection, false);
    if (!app->historyRun.started) {
        HistoryBegin(app);
        ++app->batchFailed;
    }
    /* Setup can fail synchronously after BeginSync has started history. */
    if (!app->job) EvtWakeup();
    UpdateControls(app);
}

static void RemoveFolder(App *app, UInt16 index)
{
    ClosePresence(app);
    UInt16 count = --app->prefs.count - index;
    MemMove(&app->prefs.folders[index], &app->prefs.folders[index + 1],
            count * sizeof(FolderPrefs));
    MemMove(&app->prefs.folderOptions[index], &app->prefs.folderOptions[index + 1],
            count * sizeof(FolderOptions));
    MemSet(&app->prefs.folderOptions[app->prefs.count], sizeof(FolderOptions), 0);
    MemMove(&app->folderLabels[index], &app->folderLabels[index + 1],
            count * sizeof(app->folderLabels[0]));
    MemMove(&app->folderStatus[index], &app->folderStatus[index + 1],
            count * sizeof(app->folderStatus[0]));
    MemMove(&app->folderReport[index], &app->folderReport[index + 1],
            count * sizeof(app->folderReport[0]));
    app->selectedFolder = app->prefs.count ? 0 : noListSelection;
    app->activeFolder = 0;
}

static void ForgetPeer(App *app, UInt16 index)
{
    ClosePresence(app);
    RetryPresence(app);
    if (app->presencePeer == index + 1) {
        app->presencePeer = 0;
        app->autoSyncPaused = false;
    } else if (app->presencePeer > index + 1) {
        --app->presencePeer;
    }
    PrefSetAppPreferences(APP_CREATOR, PRESENCE_PREF, PRESENCE_PREF_VERSION,
        &app->presencePeer, sizeof(app->presencePeer), true);
    for (UInt16 i = app->prefs.count; i > 0;) {
        FolderPrefs *folder = &app->prefs.folders[--i];
        if (folder->peer == index) RemoveFolder(app, i);
        else if (folder->peer != NO_PEER && folder->peer > index) --folder->peer;
    }
    UInt16 count = --app->prefs.peerCount - index;
    MemMove(&app->prefs.peers[index], &app->prefs.peers[index + 1],
            count * sizeof(PairedPeer));
    MemMove(&app->names.peers[index], &app->names.peers[index + 1],
            count * sizeof(app->names.peers[0]));
    MemMove(&app->peerLastConnected[index], &app->peerLastConnected[index + 1],
            count * sizeof(app->peerLastConnected[0]));
    MemSet(&app->names.peers[app->prefs.peerCount], sizeof(app->names.peers[0]), 0);
    app->peerLastConnected[app->prefs.peerCount] = 0;
    app->selectedPeer = app->prefs.peerCount ? 0 : noListSelection;
    SavePrefs(app);
    SaveFolderLabels(app);
    SaveNames(app);
    app->redraw = true;
}

static Boolean MainEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent:
    case frmUpdateEvent:
        FrmSetControlGroupSelection(FrmGetActiveForm(), 1,
            app->tab);
        FrmDrawForm(FrmGetActiveForm());
        UpdateControls(app);
        DrawDashboard(app);
        return true;
    case menuEvent:
        if (event->data.menu.itemID == HistoryMenuItem ||
            event->data.menu.itemID == ScheduleMenuItem) {
            app->historyPage = 0;
            FrmGotoForm(event->data.menu.itemID == HistoryMenuItem ? HistoryForm : ScheduleForm);
            return true;
        }
        if (event->data.menu.itemID == AboutMenuItem) {
            FrmPopupForm(AboutForm);
            return true;
        }
        if (event->data.menu.itemID == MyNameMenuItem) {
            if (app->job) ShowNotice("Stop sync before renaming this Palm.");
            else {
                app->namingLocal = true;
                FrmPopupForm(NameForm);
            }
            return true;
        }
        if (event->data.menu.itemID != SettingsMenuItem) return false;
        if (app->job) {
            ShowNotice("Stop sync before changing settings.");
        } else {
            ClosePresence(app);
            RetryPresence(app);
            app->editingPeer = app->selectedPeer;
            FrmGotoForm(SettingsForm);
        }
        return true;
    case lstSelectEvent:
        if (event->data.lstSelect.listID == PairedList) {
            app->selectedPeer = event->data.lstSelect.selection;
            ShowObject(FrmGetActiveForm(), EditPeerButton, !app->job && app->selectedPeer >= 0);
            ShowObject(FrmGetActiveForm(), ForgetPeerButton, !app->job && app->selectedPeer >= 0);
            ShowObject(FrmGetActiveForm(), PeerNameButton, !app->job && app->selectedPeer >= 0);
            CtlSetValue(Object(StayConnectedCheckbox), SelectedPresence(app));
            ShowObject(FrmGetActiveForm(), StayConnectedCheckbox,
                !app->job && app->selectedPeer >= 0);
            app->redraw = true;
            return true;
        }
        if (event->data.lstSelect.listID != FolderList) return false;
        app->selectedFolder = event->data.lstSelect.selection;
        ShowObject(FrmGetActiveForm(), FolderDetailsButton,
            app->selectedFolder >= 0 && app->folderStatus[app->selectedFolder][0]);
        app->redraw = true;
        return true;
    case ctlSelectEvent:
        switch (event->data.ctlSelect.controlID) {
        case VersionsButton:
            if (!app->job && app->selectedFolder >= 0) {
                app->versionStamp = 0;
                app->versionPath[0] = 0;
                FrmPopupForm(VersionsForm);
            }
            return true;
        case PeerNameButton:
            if (!app->job && app->selectedPeer >= 0) {
                app->namingLocal = false;
                FrmPopupForm(NameForm);
            }
            return true;
        case ResumeAutoButton:
            app->autoSyncPaused = app->autoSyncWait = false;
            ClosePresence(app);
            SetStatus(app, "Automatic sync enabled.");
            UpdateControls(app);
            return true;
        case ForgetPeerButton:
            if (!app->job && app->selectedPeer >= 0 && FrmAlert(ForgetPeerAlert) == 0) {
                ForgetPeer(app, app->selectedPeer);
                UpdateControls(app);
            }
            return true;
        case StayConnectedCheckbox:
            if (!app->job && app->selectedPeer >= 0) {
                ClosePresence(app);
                RetryPresence(app);
                app->presencePeer = CtlGetValue(Object(StayConnectedCheckbox)) ?
                    app->selectedPeer + 1 : 0;
                app->autoSyncPaused = app->autoSyncWait = false;
                PrefSetAppPreferences(APP_CREATOR, PRESENCE_PREF, PRESENCE_PREF_VERSION,
                    &app->presencePeer, sizeof(app->presencePeer), true);
            }
            return true;
        case SyncTab:
        case DevicesTab:
        case FoldersTab:
            app->tab = event->data.ctlSelect.controlID;
            UpdateControls(app);
            DrawDashboard(app);
            return true;
        case SyncButton:
        case SyncAllButton:
        case SyncFolderButton:
            if (event->data.ctlSelect.controlID == SyncFolderButton && app->selectedFolder < 0)
                return true;
            BeginSync(app, event->data.ctlSelect.controlID == SyncFolderButton ?
                app->selectedFolder : noListSelection, false);
            app->tab = SyncTab;
            FrmSetControlGroupSelection(FrmGetActiveForm(), 1, SyncTab);
            UpdateControls(app);
            DrawDashboard(app);
            return true;
        case AddPeerButton:
        case EditPeerButton:
            ClosePresence(app);
            RetryPresence(app);
            app->editingPeer = event->data.ctlSelect.controlID == AddPeerButton ?
                noListSelection : app->selectedPeer;
            FrmGotoForm(SettingsForm);
            return true;
        case AddFolderButton:
            ClosePresence(app);
            if (app->prefs.count >= SYNC_MAX_FOLDERS) {
                ShowNotice("This Palm can configure up to eight folders.");
                return true;
            }
            app->editingFolder = noListSelection;
            app->offeredPeer = noListSelection;
            app->chosenPeer = app->prefs.peerCount == 1 ? 0 : noListSelection;
            app->chosenCard = vfsInvalidVolRef;
            FrmGotoForm(FolderForm);
            return true;
        case EditFolderButton:
            if (app->selectedFolder < 0) return true;
            ClosePresence(app);
            app->editingFolder = app->selectedFolder;
            app->chosenPeer = app->prefs.folders[app->editingFolder].peer;
            app->chosenCard = vfsInvalidVolRef;
            FrmGotoForm(FolderForm);
            return true;
        case StopButton:
            if (app->job) {
                app->stopped = true;
                if (app->autoSync) {
                    app->autoSyncPaused = true;
                    SetStatus(app, "Automatic sync paused.");
                }
                sync_stop(app->job);
            }
            return true;
        case FolderDetailsButton:
            if (app->selectedFolder < 0) return true;
            app->shownReport = app->folderReport[app->selectedFolder];
            if (!*app->shownReport) app->shownReport = app->folderStatus[app->selectedFolder];
            FrmPopupForm(ReportForm);
            return true;
        case DetailsButton:
            app->shownReport = app->report;
            FrmPopupForm(ReportForm);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static void ShowIdentityQr(App *app)
{
    if (!EnsureIdentity(app)) return;
    BEP_CALL(app, device_id_format)(app->identity.fingerprint, app->deviceQr.id);
    MemHandle code = DmGetResource('armc', 3);
    Boolean generated = false;
    if (code) {
        NativeFuncType *entry = MemHandleLock(code);
        if (entry) {
            generated = PceNativeCall(entry, &app->deviceQr) == 1;
            MemHandleUnlock(code);
        }
        DmReleaseResource(code);
    }
    if (!generated) {
        ShowNotice("Could not generate the Device ID QR code.");
        return;
    }
    FrmPopupForm(IdentityQrForm);
}

static void DrawIdentityQr(const App *app)
{
    enum { moduleSize = 3, quietZone = 4 };
    Coord size = app->deviceQr.qr[0];
    Coord width = (size + 2 * quietZone) * moduleSize;
    RectangleType background = {{(160 - width) / 2, 17}, {width, width}};
    const RGBColorType white = {0, 255, 255, 255}, black = {0, 0, 0, 0};
    Boolean locked = WinScreenLock(winLockCopy) != NULL;
    WinPushDrawState();
    WinSetDrawMode(winPaint);
    WinSetPatternType(blackPattern);
    WinSetForeColorRGB(&white, NULL);
    WinPaintRectangle(&background, 0);
    WinSetForeColorRGB(&black, NULL);

    Coord left = background.topLeft.x + quietZone * moduleSize;
    Coord top = background.topLeft.y + quietZone * moduleSize;
    for (Coord y = 0; y < size; ++y) {
        for (Coord x = 0; x < size; ++x) {
            UInt16 bit = y * size + x;
            if (app->deviceQr.qr[(bit >> 3) + 1] & (1U << (bit & 7))) {
                RectangleType module = {{left + x * moduleSize, top + y * moduleSize},
                                        {moduleSize, moduleSize}};
                WinPaintRectangle(&module, 0);
            }
        }
    }
    WinPopDrawState();
    if (locked) WinScreenUnlock();
}

static Boolean IdentityQrEvent(const App *app, const EventType *event)
{
    switch (event->eType) {
    case frmOpenEvent:
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        DrawIdentityQr(app);
        return true;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == IdentityQrDoneButton) {
            FrmReturnToForm(SettingsForm);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static void ClearStylusSamples(App *app)
{
    if (app->stylusSamples) {
        volatile UInt8 *bytes = (volatile UInt8 *)app->stylusSamples;
        UInt16 length = sizeof(*app->stylusSamples) * PALM_TLS_STYLUS_MAX_POINTS;
        while (length--) *bytes++ = 0;
        MemPtrFree(app->stylusSamples);
        app->stylusSamples = NULL;
    }
    if (app->stylusArmlet) {
        if (app->readStylus) MemHandleUnlock(app->stylusArmlet);
        DmReleaseResource(app->stylusArmlet);
        app->stylusArmlet = NULL;
        app->readStylus = NULL;
    }
    app->stylusCount = app->stylusPoints = app->stylusStrokeStart = 0;
    app->stylusDown = false;
}

static void StartStylus(App *app)
{
    UInt32 device = 0, rom = 0;
    if (FtrGet(sysFtrCreator, sysFtrNumROMVersion, &rom) != errNone ||
        (rom >> 24) != 5 ||
        FtrGet(sysFtrCreator, sysFtrNumOEMDeviceID, &device) != errNone ||
        (device != 'Zir4' && device != 'D050' && device != 'Zi72')) {
        ShowNotice("Stylus seeding requires a Tungsten E2, Palm TX or Zire 72.");
        return;
    }
    if (FrmAlert(StylusWarning) != 0) return;
    app->stylusPoll = device != 'Zir4';
    app->stylusArmlet = DmGetResource('armc', 2);
    if (app->stylusArmlet)
        app->readStylus = MemHandleLock(app->stylusArmlet);
    if (app->readStylus)
        app->stylusSamples = MemPtrNew(sizeof(*app->stylusSamples) *
            PALM_TLS_STYLUS_MAX_POINTS);
    if (!app->stylusSamples) {
        ClearStylusSamples(app);
        ShowNotice("Could not start stylus capture.");
        return;
    }
    FrmPopupForm(StylusForm);
}

_Static_assert(3 * PALM_TLS_STYLUS_POINTS <= PALM_TLS_STYLUS_MAX_POINTS,
    "Stylus capture buffer cannot hold all stroke boundaries");

static const RectangleType stylusPad = {{5, 42}, {150, 70}};

static void DrawStylusCount(const App *app)
{
    RectangleType status = {{4, 115}, {152, 25}};
    Boolean enough = app->stylusPoints >= PALM_TLS_STYLUS_POINTS;
    WinEraseRectangle(&status, 0);
    WinPushDrawState();
    DrawBar(117, Ratio(app->stylusPoints, PALM_TLS_STYLUS_POINTS, 100), false, 0);
    WinPopDrawState();
    const Char *hint = enough ? (app->stylusDown ? "Lift the stylus." : "Ready to use seed.") :
        "Keep drawing.";
    TextLine(hint, 5, 127, 150, stdFont);
    CtlSetEnabled(Object(StylusAcceptButton), enough && !app->stylusDown);
}

static void SampleStylusMove(App *app, Coord x, Coord y, UInt32 tick)
{
    if (RctPtInRectangle(x, y, &stylusPad) &&
        RctPtInRectangle(app->stylusX, app->stylusY, &stylusPad) &&
        (x != app->stylusX || y != app->stylusY))
        WinDrawLine(app->stylusX, app->stylusY, x, y);
    app->stylusX = x;
    app->stylusY = y;
    const PalmTlsStylusSample *last = &app->stylusSamples[app->stylusCount - 1];
    PointType raw = {0};
    if (app->stylusPoints >= PALM_TLS_STYLUS_POINTS || tick == last->tick ||
        PceNativeCall(app->readStylus, &raw) != errNone ||
        (raw.x == last->rawX && raw.y == last->rawY)) return;
    app->stylusSamples[app->stylusCount++] = (PalmTlsStylusSample){
        .tick = tick, .rawX = raw.x, .rawY = raw.y, .phase = PALM_TLS_STYLUS_MOVE
    };
    if (++app->stylusPoints % 4 == 0) DrawStylusCount(app);
}

static Boolean CaptureStylus(App *app, const EventType *event)
{
    if (FrmGetActiveFormID() != StylusForm || !app->stylusSamples) return false;
    UInt16 phase;
    PointType raw = {0};
    UInt32 tick = TimGetTicks();
    switch (event->eType) {
    case penDownEvent:
        if (app->stylusDown || app->stylusPoints >= PALM_TLS_STYLUS_POINTS ||
            !RctPtInRectangle(event->screenX, event->screenY, &stylusPad))
            return false;
        if (PceNativeCall(app->readStylus, &raw) != errNone) return true;
        app->stylusDown = true;
        app->stylusStrokeStart = app->stylusCount;
        phase = PALM_TLS_STYLUS_DOWN;
        break;
    case penMoveEvent:
        if (!app->stylusDown) return false;
        SampleStylusMove(app, event->screenX, event->screenY, tick);
        return true;
    case nilEvent: {
        if (!app->stylusDown || !app->stylusPoll) return false;
        Int16 x, y;
        Boolean down;
        EvtGetPen(&x, &y, &down);
        if (down) SampleStylusMove(app, x, y, tick);
        return true;
    }
    case penUpEvent:
        if (!app->stylusDown) return false;
        app->stylusDown = false;
        if (app->stylusCount == app->stylusStrokeStart + 1) {
            /* Discard taps so they cannot fill the sample buffer. */
            app->stylusCount = app->stylusStrokeStart;
            return true;
        }
        phase = PALM_TLS_STYLUS_UP;
        break;
    default:
        return false;
    }
    /* At most two boundary events for each stroke with a qualifying move. */
    app->stylusSamples[app->stylusCount++] = (PalmTlsStylusSample){
        .tick = tick, .rawX = raw.x, .rawY = raw.y, .phase = phase
    };
    app->stylusX = event->screenX;
    app->stylusY = event->screenY;
    if (phase == PALM_TLS_STYLUS_UP) DrawStylusCount(app);
    return true;
}

static Boolean StylusEvent(App *app, const EventType *event)
{
    if (event->eType == frmOpenEvent || event->eType == frmUpdateEvent) {
        FrmDrawForm(FrmGetActiveForm());
        WinDrawRectangleFrame(simpleFrame, &stylusPad);
        DrawStylusCount(app);
        return true;
    }
    if (event->eType != ctlSelectEvent) return false;
    switch (event->data.ctlSelect.controlID) {
    case StylusAcceptButton: {
        const Char *error = sync_seed_random(&app->pairingRandom,
            app->stylusSamples, app->stylusCount);
        ClearStylusSamples(app);
        FrmReturnToForm(SettingsForm);
        if (error) ShowNotice(error);
        else EnsureIdentity(app);
        return true;
    }
    case StylusCancelButton:
        ClearStylusSamples(app);
        FrmReturnToForm(SettingsForm);
        return true;
    default:
        return false;
    }
}

static void StopDiscovery(App *app)
{
    Err error;
    if (app->discoveryListening)
        NetLibSocketClose(app->discoveryNet, app->discoverySocket, 0, &error);
    if (app->discoveryOpen) NetLibClose(app->discoveryNet, false);
    if (app->discoveryLoaded) SysLibRemove(app->discoveryNet);
    app->discoveryListening = app->discoveryOpen = app->discoveryLoaded = false;
}

static const Char *OpenDiscovery(App *app)
{
    if (SysLibFind("Net.lib", &app->discoveryNet) != errNone) {
        if (SysLibLoad(netLibType, netCreator, &app->discoveryNet) != errNone)
            return "NetLib is unavailable.";
        app->discoveryLoaded = true;
    }
    UInt16 interfaceErrors = 0;
    Err error = NetLibOpen(app->discoveryNet, &interfaceErrors);
    if (error != errNone && error != netErrAlreadyOpen)
        return "Check Network preferences.";
    app->discoveryOpen = true;
    app->discoverySocket = NetLibSocketOpen(app->discoveryNet, netSocketAddrINET,
        netSocketTypeDatagram, netSocketProtoIPUDP, 0, &error);
    if (app->discoverySocket < 0) return "Could not open UDP socket.";
    app->discoveryListening = true;
    NetSocketAddrINType address = {netSocketAddrINET, DISCOVERY_PORT, 0};
    if (NetLibSocketBind(app->discoveryNet, app->discoverySocket,
        (NetSocketAddrType *)&address, sizeof(address), 0, &error) < 0)
        return "Could not listen on UDP 21027.";
    return NULL;
}

static void DrawDiscoveryStatus(const App *app)
{
    RectangleType area = {{5, 112}, {150, 25}};
    WinEraseRectangle(&area, 0);
    const Char *status = app->discoveryStatus;
    if (!status) status = "Listening for up to 60 seconds.";
    TextLine(status, 5, 113, 150, stdFont);
    if (app->discoveryStatus && !app->discoveryCount) {
        const Char *hint = "Check the LAN and peer settings.";
        TextLine(hint, 5, 125, 150, stdFont);
    }
}

static void StartDiscovery(App *app)
{
    StopDiscovery(app);
    app->discoveryCount = 0;
    ListType *list = Object(DiscoveryList);
    LstSetListChoices(list, app->discoveryChoices, 0);
    LstDrawList(list);
    app->discoveryStatus = OpenDiscovery(app);
    if (app->discoveryStatus) StopDiscovery(app);
    app->discoveryStart = TimGetTicks();
    DrawDiscoveryStatus(app);
}

static void StepDiscovery(App *app)
{
    if (TimGetTicks() - app->discoveryStart >= 60UL * SysTicksPerSecond()) {
        StopDiscovery(app);
        app->discoveryStatus = app->discoveryCount ? "Scan finished." : "No peers found.";
        DrawDiscoveryStatus(app);
        return;
    }
    UInt8 packet[DISCOVERY_PACKET_MAX + 1];
    NetSocketAddrINType sender = {netSocketAddrINET, 0, 0};
    UInt16 senderLength = sizeof(sender);
    Err error = errNone;
    Int16 count = NetLibReceive(app->discoveryNet, app->discoverySocket,
        packet, sizeof(packet), 0, &sender, &senderLength, 0, &error);
    if (count < 0) {
        if (error == netErrTimeout || error == netErrWouldBlock ||
            error == netErrMessageTooBig) return;
        StopDiscovery(app);
        app->discoveryStatus = "Could not read announcements.";
        DrawDiscoveryStatus(app);
        return;
    }
    if (count == 0) return;
    DiscoveryPeer peer;
    if (senderLength < sizeof(sender) || sender.family != netSocketAddrINET ||
        !BEP_CALL(app, discovery_parse)(packet, count, sender.addr, &peer) ||
        MemCmp(peer.id, app->identity.fingerprint, sizeof(peer.id)) == 0)
        return;
    UInt16 item = 0;
    while (item < app->discoveryCount &&
        MemCmp(peer.id, app->discovered[item].id, sizeof(peer.id)) != 0) ++item;
    if (item == MAX_DISCOVERED_PEERS) return;
    if (item == app->discoveryCount) ++app->discoveryCount;
    else if (StrCompare(peer.address, app->discovered[item].address) == 0) return;
    app->discovered[item] = peer;
    Char id[DEVICE_ID_TEXT_SIZE];
    BEP_CALL(app, device_id_format)(peer.id, id);
    id[7] = 0;
    StrPrintF(app->discoveryRows[item], "%s  %s", id, peer.address);
    app->discoveryChoices[item] = app->discoveryRows[item];
    ListType *list = Object(DiscoveryList);
    LstSetListChoices(list, app->discoveryChoices, app->discoveryCount);
    LstDrawList(list);
}

static Boolean DiscoveryEvent(App *app, const EventType *event)
{
    switch (event->eType) {
    case frmOpenEvent:
        FrmDrawForm(FrmGetActiveForm());
        StartDiscovery(app);
        return true;
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        DrawDiscoveryStatus(app);
        return true;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == DiscoveryRetryButton) {
            StartDiscovery(app);
            return true;
        }
        if (event->data.ctlSelect.controlID == DiscoveryBackButton) {
            StopDiscovery(app);
            FrmReturnToForm(SettingsForm);
            return true;
        }
        break;
    case lstSelectEvent: {
        Int16 item = event->data.lstSelect.selection;
        if (item < 0 || item >= (Int16)app->discoveryCount) return true;
        const DiscoveryPeer *peer = &app->discovered[item];
        Char id[DEVICE_ID_TEXT_SIZE];
        FormatDeviceField(app, peer->id, id);
        if (FrmCustomAlert(DiscoveryConfirm, id, "", "") == 0) {
            StopDiscovery(app);
            FrmReturnToForm(SettingsForm);
            FillPeer(app, peer->address, peer->id);
        }
        return true;
    }
    default:
        break;
    }
    return false;
}

/* Save by certificate ID so rediscovery updates the address without
 * changing any folder assignments. Choosing another ID adds a peer. */
static Boolean SavePeer(App *app)
{
    const Char *address = FldGetTextPtr(Object(AddressField));
    const Char *id = FldGetTextPtr(Object(PeerField));
    if ((!address || !*address) && (!id || !*id)) return true;
    UInt8 digest[32];
    uint32_t ip;
    uint16_t port;
    if (!address || !BEP_CALL(app, peer_parse_address)(address, &ip, &port)) {
        ShowNotice("Enter an IPv4 address or find a LAN peer.");
        return false;
    }
    if (!id || !BEP_CALL(app, device_id_parse)(id, digest) ||
        MemCmp(digest, app->identity.fingerprint, sizeof(digest)) == 0) {
        ShowNotice("Enter the peer's Device ID.");
        return false;
    }
    UInt16 index = 0;
    while (index < app->prefs.peerCount &&
        MemCmp(digest, app->prefs.peers[index].id, sizeof(digest)) != 0) ++index;
    if (index == MAX_PEERS) {
        ShowNotice("This Palm can save up to six devices.");
        return false;
    }
    if (index == app->prefs.peerCount) ++app->prefs.peerCount;
    PairedPeer *peer = &app->prefs.peers[index];
    MemMove(peer->id, digest, sizeof(peer->id));
    Copy(peer->address, address, sizeof(peer->address));
    app->selectedPeer = index;
    SavePrefs(app);
    return true;
}

static void ShowFolderPeers(App *app)
{
    PeerLabels(app, false);
    LstSetListChoices(Object(SourceList), app->peerChoices, app->prefs.peerCount);
    Boolean chosen = app->chosenPeer >= 0 && app->chosenPeer < (Int16)app->prefs.peerCount;
    LstSetSelection(Object(SourceList), chosen ? app->chosenPeer : noListSelection);
    CtlSetEnabled(Object(SourceTrigger), app->prefs.peerCount != 0);
    CtlSetLabel(Object(SourceTrigger), chosen ? app->peerLabels[app->chosenPeer] : "Choose peer");
}

static Boolean NameEvent(App *app, const EventType *event)
{
    if (event->eType == frmOpenEvent) {
        FormType *form = FrmGetActiveForm();
        if (!app->namingLocal) FrmCopyLabel(form, NameLabel, "Name on this Palm");
        FrmDrawForm(form);
        const Char *value = app->namingLocal ? app->names.local :
            PeerName(app, app->selectedPeer);
        SetField(NameField, app->namingLocal && !value[0] ? "PalmSyncthing" : value);
        FrmSetFocus(form, FrmGetObjectIndex(form, NameField));
        FieldType *field = Object(NameField);
        FldSetSelection(field, 0, FldGetTextLength(field));
        return true;
    }
    if (event->eType != ctlSelectEvent) return false;
    switch (event->data.ctlSelect.controlID) {
    case NameSaveButton: {
        const Char *value = FldGetTextPtr(Object(NameField));
        if (value) {
            for (const UInt8 *ch = (const UInt8 *)value; *ch; ++ch) {
                if (*ch < 32 || *ch > 126) {
                    ShowNotice("Use letters, numbers, or ASCII punctuation.");
                    return true;
                }
            }
        }
        if (app->namingLocal) {
            ClosePresence(app);
            RetryPresence(app);
            Copy(app->names.local, value, sizeof(app->names.local));
        } else {
            UInt16 peer = app->selectedPeer;
            Copy(app->names.peers[peer].alias, value, sizeof(app->names.peers[peer].alias));
        }
        SaveNames(app);
    }
    __attribute__((fallthrough));
    case NameCancelButton:
        FrmReturnToForm(MainForm);
        FrmUpdateForm(MainForm, frmRedrawUpdateCode);
        return true;
    default:
        return false;
    }
}

static void DrawVersion(UInt32 seconds)
{
    RectangleType status = {{4, 64}, {152, 19}};
    WinEraseRectangle(&status, 0);
    if (!seconds) {
        TextLine("Enter a path and tap Find latest.", 5, 66, 150, stdFont);
        return;
    }
    DateTimeType stamp;
    Char date[dateStringLength], time[timeStringLength], label[42];
    TimSecondsToDateTime(seconds, &stamp);
    DateToAscii(stamp.month, stamp.day, stamp.year,
                (DateFormatType)PrefGetPreference(prefDateFormat), date);
    TimeToAscii(stamp.hour, stamp.minute, (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
    StrPrintF(label, "Saved %s %s", date, time);
    TextLine(label, 5, 66, 150, stdFont);
}

static Boolean VersionsEvent(App *app, const EventType *event)
{
    if (event->eType == frmOpenEvent || event->eType == frmUpdateEvent) {
        FrmDrawForm(FrmGetActiveForm());
        if (event->eType == frmOpenEvent)
            FrmSetFocus(FrmGetActiveForm(), FrmGetObjectIndex(FrmGetActiveForm(), VersionPathField));
        DrawVersion(app->versionStamp);
        return true;
    }
    if (event->eType != ctlSelectEvent) return false;
    UInt16 button = event->data.ctlSelect.controlID;
    if (button == VersionsDoneButton) {
        FrmReturnToForm(MainForm);
        return true;
    }
    const Char *path = FldGetTextPtr(Object(VersionPathField));
    if (!SD_CALL(app, storage_path_valid)(path)) {
        ShowNotice("Enter a file path relative to this folder.");
        return true;
    }
    if (button != VersionFindButton &&
        (!app->versionStamp || StrCompare(path, app->versionPath) != 0)) {
        ShowNotice("Tap Find latest for this file first.");
        return true;
    }
    const FolderDestination *folder = &app->prefs.folders[app->selectedFolder].saved;
    PalmStorage store;
    SD_CALL(app, storage_init)(&store);
    StorageResult result = folder->bound ? SD_CALL(app, storage_open)(&store, folder->destination,
        &folder->binding) : storageNoCard;
    if (result == storageOk) {
        if (button == VersionRestoreButton) {
            result = SD_CALL(app, storage_version_restore)(&store, path, app->versionStamp,
                FldGetTextPtr(Object(VersionCopyField)));
            if (result == storageOk) ShowNotice("Version saved to the new path.");
        } else {
            UInt32 found;
            result = SD_CALL(app, storage_version_find)(&store, path,
                button == VersionOlderButton ? app->versionStamp : 0, &found);
            if (result == storageOk && found) {
                app->versionStamp = found;
                Copy(app->versionPath, path, sizeof(app->versionPath));
                DrawVersion(found);
            } else if (result == storageOk) {
                if (button == VersionFindButton) {
                    app->versionStamp = 0;
                    DrawVersion(0);
                }
                ShowNotice("No saved version at this position.");
            }
        }
    }
    SD_CALL(app, storage_close)(&store);
    if (result != storageOk) ShowNotice(SD_CALL(app, storage_error_text)(result));
    return true;
}

static Boolean SettingsEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent: {
        CtlSetValue(Object(SettingsStylusCheckbox), !app->schedule.qualifiedRandomOnly);
        FrmDrawForm(FrmGetActiveForm());
        if (app->editingPeer >= 0 && app->editingPeer < (Int16)app->prefs.peerCount) {
            const PairedPeer *peer = &app->prefs.peers[app->editingPeer];
            SetField(AddressField, peer->address);
            ShowDeviceId(app, PeerField, peer->id);
        }
        ShowIdentity(app);
        return true;
    }
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == SettingsStylusCheckbox) {
            BEP_CALL(app, activity_allow_stylus_seed)(app, CtlGetValue(Object(SettingsStylusCheckbox)));
            return true;
        }
        if (event->data.ctlSelect.controlID == SettingsDoneButton) {
            if (!SavePeer(app)) return true;
            app->lastFile[0] = 0;
            app->report[0] = 0;
            app->completed = false;
            SetStatus(app, "Choose folders in the Folders tab.");
            FrmGotoForm(MainForm);
            return true;
        }
        if (event->data.ctlSelect.controlID == ImportPeerButton) {
            ImportPeer(app);
            return true;
        }
        if (event->data.ctlSelect.controlID == FindPeersButton) {
            FrmPopupForm(DiscoveryForm);
            return true;
        }
        if (event->data.ctlSelect.controlID == StylusButton) {
            StartStylus(app);
            return true;
        }
        if (event->data.ctlSelect.controlID == IdentityButton) {
            ShowIdentityQr(app);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static void ApplyDestination(App *app, const Char *path)
{
    MemHandle text = FieldText(path);
    if (!text) { ShowNotice("Not enough memory to select the folder."); return; }
    app->chosenCard = app->sdPicker.volume;
    FrmReturnToForm(FolderForm);
    SetFieldText(DestinationField, text);
    FrmUpdateForm(FolderForm, frmRedrawUpdateCode);
}

static Boolean FolderEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent:
        CtlSetValue(Object(FolderAutoCheckbox), app->editingFolder < 0 ||
            !app->prefs.folderOptions[app->editingFolder].manualOnly);
        CtlSetValue(Object(SendReceiveCheckbox), app->editingFolder >= 0 &&
            app->prefs.folderOptions[app->editingFolder].direction != SYNC_RECEIVE_ONLY);
        LstSetSelection(Object(VersionModeList), app->editingFolder < 0 ?
            VERSIONING_OFF : app->prefs.folderOptions[app->editingFolder].versioning);
        CtlSetLabel(Object(VersionModeTrigger), LstGetSelectionText(Object(VersionModeList),
            LstGetSelection(Object(VersionModeList))));
        ShowObject(FrmGetActiveForm(), RemoveFolderButton, app->editingFolder >= 0);
        ShowObject(FrmGetActiveForm(), BrowseOffersButton, app->editingFolder < 0);
        if (app->editingFolder >= 0) {
            FieldType *field = Object(FolderField);
            FieldAttrType attributes;
            FldGetAttributes(field, &attributes);
            attributes.editable = false;
            FldSetAttributes(field, &attributes);
            const FolderPrefs *folder = &app->prefs.folders[app->editingFolder];
            SetField(FolderField, folder->saved.id);
            SetField(DestinationField, folder->saved.destination);
        }
        BEP_CALL(app, sd_picker_cards)(app);
        ShowFolderPeers(app);
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case frmUpdateEvent:
        if (app->applyOffer) {
            SetField(FolderField, app->offeredFolder.id);
            app->applyOffer = false;
        }
        BEP_CALL(app, sd_picker_cards)(app);
        ShowFolderPeers(app);
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case popSelectEvent: {
        Int16 item = event->data.popSelect.selection;
        if (event->data.popSelect.controlID == SourceTrigger) {
            if (item >= 0 && item < (Int16)app->prefs.peerCount) {
                app->chosenPeer = item;
                CtlSetLabel(Object(SourceTrigger), app->peerLabels[item]);
            }
            return true;
        }
        if (event->data.popSelect.controlID != CardTrigger) return false;
        if (item >= 0 && (UInt16)item < app->cardCount) {
            app->chosenCard = app->cardRefs[item];
            CtlSetLabel(Object(CardTrigger), app->cardLabels[item]);
        }
        return true;
    }
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == PickDestinationButton) {
            BEP_CALL(app, sd_picker_open)(app, FldGetTextPtr(Object(DestinationField)));
            return true;
        }
        if (event->data.ctlSelect.controlID == BrowseOffersButton) {
            if (app->chosenPeer < 0) ShowNotice("Choose a source device first.");
            else if (EnsureIdentity(app)) FrmPopupForm(OffersForm);
            return true;
        }
        if (event->data.ctlSelect.controlID == RemoveFolderButton &&
            app->editingFolder >= 0) {
            if (FrmAlert(RemoveFolderAlert) == 0) {
                RemoveFolder(app, app->editingFolder);
                SavePrefs(app);
                SaveFolderLabels(app);
                FrmGotoForm(MainForm);
            }
            return true;
        }
        if (event->data.ctlSelect.controlID == FolderCancelButton ||
            (event->data.ctlSelect.controlID == FolderSaveButton && SaveFolder(app))) {
            FrmGotoForm(MainForm);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

static void StepOffers(App *app)
{
    if (!app->offersJob) return;
    Boolean running = sync_step(app->offersJob);
    if (running && !sync_peer_connected(app->offersJob)) return;
    UInt16 count = running ? sync_offer_count(app->offersJob) : 0;
    Char status[152];
    if (!running) sync_status(app->offersJob, status);
    sync_free(app->offersJob);
    app->offersJob = NULL;
    FrmDrawForm(FrmGetActiveForm());
    if (!count) {
        TextLine(running ? "No supported folders offered." : status, 5, 39, 150, stdFont);
        return;
    }
    for (UInt16 i = 0; i < count; ++i) {
        SyncFolderOffer *offer = &app->offers[i];
        app->offerChoices[i] = offer->label[0] ? offer->label : offer->id;
    }
    LstSetListChoices(Object(OffersList), app->offerChoices, count);
    ShowObject(FrmGetActiveForm(), OffersList, true);
}

static Boolean OffersEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent: {
        FrmDrawForm(FrmGetActiveForm());
        ClosePresence(app);
        const Char *error = LoadPeer(app, app->chosenPeer, &app->offersSettings);
        if (!error)
            app->offersJob = sync_browse_start(&app->offersSettings, &app->identity,
                                              app->offers, &error);
        TextLine(error ? error : "Looking for shared folders...", 5, 39, 150, stdFont);
        return true;
    }
    case lstSelectEvent:
        if (event->data.lstSelect.listID != OffersList || event->data.lstSelect.selection < 0)
            return false;
        app->offeredFolder = app->offers[event->data.lstSelect.selection];
        app->offeredPeer = app->chosenPeer;
        app->applyOffer = true;
        break;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID != OffersBackButton) return false;
        if (app->offersJob) sync_free(app->offersJob);
        app->offersJob = NULL;
        break;
    default:
        return false;
    }
    FrmReturnToForm(FolderForm);
    FrmUpdateForm(FolderForm, frmRedrawUpdateCode);
    return true;
}

static Boolean ReportEvent(App *app, const EventType *event)
{
    FieldType *field = Object(ReportField);
    if (event->eType == frmOpenEvent) {
        FldSetTextPtr(field, app->shownReport);
        FldRecalculateField(field, false);
        FrmDrawForm(FrmGetActiveForm());
        return true;
    }
    if (event->eType != ctlSelectEvent) return false;
    switch (event->data.ctlSelect.controlID) {
    case ReportDoneButton:
        FldSetTextPtr(field, NULL);
        FrmReturnToForm(MainForm);
        return true;
    case ReportUpButton:
        FldScrollField(field, 8, winUp);
        return true;
    case ReportDownButton:
        FldScrollField(field, 8, winDown);
        return true;
    }
    return false;
}

static void OpenProjectLink(void)
{
    static const Char projectUrl[] = "https://github.com/" AboutGitHubProject;
    DmSearchStateType search;
    UInt16 card;
    LocalID browser;
    if (!DmGetNextDatabaseByTypeCreator(true, &search, sysFileTApplication, 'BLZ5',
                                       true, &card, &browser)) {
        Char *url = MemPtrNew(sizeof(projectUrl));
        if (url) {
            MemMove(url, projectUrl, sizeof(projectUrl));
            // The system owns the URL after a successful app switch.
            if (!MemPtrSetOwner(url, 0) &&
                !SysUIAppSwitch(card, browser, sysAppLaunchCmdGoToURL, url)) return;
            MemPtrFree(url);
        }
    }
    ClipboardAddItem(clipboardText, projectUrl, sizeof(projectUrl) - 1);
    FrmAlert(AboutGitHubAlert);
}

static Boolean FormEvent(EventPtr event)
{
    UInt32 state;
    if (FtrGet(APP_CREATOR, APP_STATE, &state) != errNone) return false;
    App *app = (App *)state;
    switch (FrmGetActiveFormID()) {
    case HistoryForm:
    case ScheduleForm:
        return BEP_CALL(app, activity_form)(app, event);
    case AboutForm:
        if (event->eType == frmOpenEvent || event->eType == frmUpdateEvent) {
            FrmDrawForm(FrmGetActiveForm());
            WinDrawLine(32, 123, 139, 123);
            return true;
        }
        if (event->eType == ctlSelectEvent) {
            if (event->data.ctlSelect.controlID == AboutGitHubButton) OpenProjectLink();
            else if (event->data.ctlSelect.controlID == AboutDoneButton) FrmReturnToForm(MainForm);
            else return false;
            return true;
        }
        return false;
    case NameForm: return NameEvent(app, event);
    case VersionsForm: return VersionsEvent(app, event);
    case SettingsForm: return SettingsEvent(app, event);
    case StylusForm: return StylusEvent(app, event);
    case DiscoveryForm: return DiscoveryEvent(app, event);
    case IdentityQrForm: return IdentityQrEvent(app, event);
    case FolderForm: return FolderEvent(app, event);
    case SdPickerForm: return BEP_CALL(app, sd_picker_event)(app, event, ApplyDestination);
    case OffersForm: return OffersEvent(app, event);
    case ReportForm: return ReportEvent(app, event);
    default: return MainEvent(app, event);
    }
}

static Err CardNotify(SysNotifyParamType *event)
{
    App *app = event->userDataP;
    if (event->notifyType == sysNotifyVolumeUnmountedEvent) {
        UInt16 volume = (UInt16)(UInt32)event->notifyDetailsP;
        if (app->job) sync_card_removed(app->job, volume);
        if (app->presence) sync_card_removed(app->presence, volume);
        app->autoSyncWait = false;
        if (app->chosenCard == volume) app->chosenCard = vfsInvalidVolRef;
        if (app->sdPicker.volume == volume) app->sdPicker.volume = vfsInvalidVolRef;
    } else if (event->notifyType == sysNotifyVolumeMountedEvent) {
        app->cardMounted = true;
    }
    EventType update;
    MemSet(&update, sizeof(update), 0);
    update.eType = frmUpdateEvent;
    update.data.frmUpdate.formID = FrmGetActiveFormID();
    EvtAddEventToQueue(&update);
    return errNone;
}

static Err WakeNotify(SysNotifyParamType *event)
{
    App *app = event->userDataP;
    app->wokeUp = true;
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
        Int32 timeout = sync_event_timeout(app->job);
        if (!app->job && app->presencePeer &&
            (app->presence || FrmGetActiveFormID() == MainForm))
            timeout = app->presence ? sync_event_timeout(app->presence) : SysTicksPerSecond() / 2;
        if (app->discoveryListening) timeout = 5;
        if (app->offersJob) timeout = sync_event_timeout(app->offersJob);
        if (app->stylusDown && app->stylusPoll) timeout = 1;
        EvtGetEvent(&event, timeout);
#ifdef PALMSYNCTHING_BENCHMARK
        if (app->job) sync_benchmark_event_wait(app->job, TimGetTicks() - waitStarted);
#endif
        if (event.eType == appStopEvent) break;
        if (app->wokeUp) {
            app->wokeUp = false;
            if (app->job) sync_stop(app->job);
            ClosePresence(app);
            RetryPresence(app);
            app->autoSyncWait = false;
        }
        if (app->cardMounted && !app->job) {
            app->cardMounted = false;
            ClosePresence(app);
            RetryPresence(app);
        }
        if (CaptureStylus(app, &event)) continue;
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
        if (app->discoveryListening && FrmGetActiveFormID() == DiscoveryForm)
            StepDiscovery(app);
        if (app->offersJob && FrmGetActiveFormID() == OffersForm)
            StepOffers(app);
        if (app->job) {
            Char status[152];
            EvtResetAutoOffTimer();
            HistoryPhase(app, sync_phase(app->job));
            Boolean running = sync_step(app->job);
            if (!app->notedPeerConnection && sync_peer_connected(app->job)) {
                app->notedPeerConnection = true;
                NotePeerConnection(app, app->activePeer, app->job);
            }
            sync_status(app->job, status);
            /* File transitions can toggle the status several times per file.
             * Use the progress timer for intermediate paints. Completion,
             * errors and user controls still force an immediate redraw. */
            if (app->nextFolder < app->groupEnd && StrCompare(status, app->status) != 0)
                Copy(app->status, status, sizeof(app->status));
            if (app->nextFolder < app->groupEnd && (!running || sync_folder_finished(app->job))) {
                SyncProgress progress;
                sync_progress(app->job, &progress);
                Copy(app->lastFile, progress.lastDownloaded, sizeof(app->lastFile));
                app->completed = progress.completed;
                if (!sync_report(app->job, app->report)) app->report[0] = 0;
                RecordFolderResult(app, progress.partial);
                if (app->previewSync && progress.completed &&
                    FrmCustomAlert(EnableSendAlert, app->status, "", "") == 0) {
                    app->prefs.folderOptions[app->activeFolder].direction = SYNC_SEND_RECEIVE;
                    SavePrefs(app);
                    SetStatus(app, "Send & Receive enabled. Sync the folder to apply.");
                }
                if (progress.partial) app->completed = false;
                ++app->nextFolder;
                if (running) {
                    sync_next_folder(app->job);
                    if (app->nextFolder < app->groupEnd) {
                        app->activeFolder = app->order[app->nextFolder];
                        if (app->livePass)
                            sync_live_run(app->job, LiveSlot(app, app->activeFolder), true, true);
                        app->completed = false;
                        app->lastFile[0] = 0;
                        SetStatus(app, "Opening shared folder...");
                    } else if (app->autoSync || app->livePass) {
                        if (app->livePass) sync_live_idle(app->job);
                        app->presence = app->job;
                        app->presenceConnected = true;
                        app->job = NULL;
                        app->foldersFinished = true;
                        FinishBatch(app);
                        if (!app->livePass) {
                            app->autoSyncWait = true;
                            app->autoSyncSince = TimGetSeconds();
                        }
                        app->autoSync = false;
                        if (FrmGetActiveFormID() == MainForm) UpdateControls(app);
                    }
                }
                app->redraw = true;
            }
            if (!running) {
                if (app->scheduledRun) sync_free_scheduled(app->job);
                else sync_free(app->job);
                app->job = NULL;
                UInt16 until = app->stopped ? app->endFolder : app->groupEnd;
                while (app->nextFolder < until) {
                    UInt16 index = app->order[app->nextFolder++];
                    Copy(app->folderStatus[index], app->stopped ? "Stopped." : "Connection interrupted.",
                         sizeof(app->folderStatus[index]));
                    app->folderReport[index][0] = 0;
                    if (!app->stopped) ++app->batchFailed;
                }
                if (!app->stopped && app->nextFolder < app->endFolder) {
                    app->lastFile[0] = 0;
                    StartPeerGroup(app);
                } else {
                    app->foldersFinished = !app->stopped;
                    if (!app->batch) SetStatus(app, app->folderStatus[app->activeFolder]);
                    FinishBatch(app);
                    if (app->autoSync && app->stopped)
                        SetStatus(app, "Automatic sync paused.");
                    if ((app->autoSync || app->livePass) && !app->stopped) PresenceFailed(app);
                    app->autoSync = false;
                }
                if (FrmGetActiveFormID() == MainForm) UpdateControls(app);
                app->redraw = true;
            }
        }
        if (app->historyRun.started && !app->job) {
            HistoryFinish(app, app->stopped ? syncResultStopped : app->batchFailed ?
                          syncResultFailed : app->batchPartial ? syncResultPartial : syncResultComplete);
            if (app->scheduledRun) {
                app->scheduledRun = false;
                ClosePresence(app);
                EvtEnqueueKey(vchrHardPower, 0, commandKeyMask);
                continue;
            }
        }
        if (event.eType == nilEvent || event.eType == frmOpenEvent || event.eType == frmUpdateEvent)
            StepSchedule(app);
        if (app->scheduledRun && !app->job) continue;
        StepPresence(app, event.eType == nilEvent || event.eType == frmOpenEvent);
        if (event.eType == nilEvent) StepAutoSync(app);
        if (app->redraw || (app->job &&
            TimGetTicks() - app->paintTick >= SysTicksPerSecond() / 6))
            DrawDashboard(app);
    } while (true);
}

static const UInt8 *LockSegment(UInt16 id, MemHandle *handle)
{
    *handle = DmGetResource('ps68', id);
    if (!*handle) return NULL;
    const UInt8 *base = MemHandleLock(*handle);
    if (!base) DmReleaseResource(*handle);
    return base;
}

static void UnlockSegment(MemHandle handle)
{
    MemHandleUnlock(handle);
    DmReleaseResource(handle);
}

UInt32 PilotMain(UInt16 command, void *commandPBP, UInt16 launchFlags)
{
    (void)launchFlags;
    MemHandle bepHandle, storageHandle;
    if (command == sysAppLaunchCmdAlarmTriggered || command == sysAppLaunchCmdSystemReset ||
        command == sysAppLaunchCmdTimeChange) {
        const UInt8 *bep = LockSegment(BepSegmentID, &bepHandle);
        if (bep) {
            UInt32 state;
            if (FtrGet(APP_CREATOR, APP_STATE, &state) != errNone) state = 0;
            /* Reset and time-change launches have different parameter blocks. */
            SysAlarmTriggeredParamType *alarm =
                command == sysAppLaunchCmdAlarmTriggered ? commandPBP : NULL;
            BEP_CALL_AT(bep, activity_alarm)((App *)state, command, alarm);
            UnlockSegment(bepHandle);
        }
        return errNone;
    }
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
    app->code.bep = LockSegment(BepSegmentID, &bepHandle);
    if (app->code.bep) app->code.storage = LockSegment(StorageSegmentID, &storageHandle);
    if (!app->code.storage) {
        if (app->code.bep) UnlockSegment(bepHandle);
        MemPtrFree(app);
        return dmErrResourceNotFound;
    }
    LoadPrefs(app);
    BEP_CALL(app, activity_load)(app);
    UInt16 namesSize = sizeof(app->names);
    if (PrefGetAppPreferences(APP_CREATOR, NAMES_PREF, &app->names, &namesSize, true)
            != NAMES_PREF_VERSION || namesSize != sizeof(app->names))
        MemSet(&app->names, sizeof(app->names), 0);
    UInt16 presenceSize = sizeof(app->presencePeer);
    if (PrefGetAppPreferences(APP_CREATOR, PRESENCE_PREF, &app->presencePeer,
            &presenceSize, true) != PRESENCE_PREF_VERSION ||
        presenceSize != sizeof(app->presencePeer) || app->presencePeer > app->prefs.peerCount)
        app->presencePeer = 0;
    app->tab = SyncTab;
    app->selectedFolder = app->prefs.count ? 0 : noListSelection;
    app->selectedPeer = app->prefs.peerCount ? 0 : noListSelection;
    app->editingPeer = noListSelection;
    UInt16 size = sizeof(app->identity);
    if (PrefGetAppPreferences(APP_CREATOR, IDENTITY_PREF, &app->identity, &size, false)
            != IDENTITY_PREF_VERSION || size != sizeof(app->identity) ||
        app->identity.certificateLength > sizeof(app->identity.certificate) ||
        app->identity.privateKeyLength > sizeof(app->identity.privateKey) ||
        !app->identity.privateKeyLength)
        MemSet(&app->identity, sizeof(app->identity), 0);

    if (FtrSet(APP_CREATOR, APP_STATE, (UInt32)app) == errNone) {
        UInt16 cardNo;
        LocalID db;
        Boolean unmount = false, mount = false, wake = false;
        if (SysCurAppDatabase(&cardNo, &db) == errNone) {
            unmount = SysNotifyRegister(cardNo, db, sysNotifyVolumeUnmountedEvent,
                CardNotify, sysNotifyNormalPriority, app) == errNone;
            mount = SysNotifyRegister(cardNo, db, sysNotifyVolumeMountedEvent,
                CardNotify, sysNotifyNormalPriority, app) == errNone;
            wake = SysNotifyRegister(cardNo, db, sysNotifyLateWakeupEvent,
                WakeNotify, sysNotifyNormalPriority, app) == errNone;
        }
        SetStatus(app, app->prefs.count ? (app->presencePeer ? "Auto sync is enabled." :
            "Tap Sync All when ready.") :
            app->prefs.peerCount ? "Add a folder in the Folders tab." :
            "Open Options > Settings to get started.");
        FrmGotoForm(MainForm);
        EventLoop(app);
        if (mount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeMountedEvent, sysNotifyNormalPriority);
        if (unmount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeUnmountedEvent, sysNotifyNormalPriority);
        if (wake) SysNotifyUnregister(cardNo, db, sysNotifyLateWakeupEvent, sysNotifyNormalPriority);
        if (app->historyRun.started) HistoryFinish(app, syncResultStopped);
        if (app->job) sync_free(app->job);
        if (app->offersJob) sync_free(app->offersJob);
        ClosePresence(app);
        StopDiscovery(app);
        ClearStylusSamples(app);
        sync_close_random(&app->pairingRandom);
        FrmCloseAllForms();
        FtrUnregister(APP_CREATOR, APP_STATE);
    }
    MemSet(&app->identity, sizeof(app->identity), 0);
    UnlockSegment(storageHandle);
    UnlockSegment(bepHandle);
    MemPtrFree(app);
    return errNone;
}
