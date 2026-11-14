#include <PalmOS.h>
#include <NotifyMgr.h>
#include <PceNativeCall.h>
#include <UIColor.h>
#include <VFSMgr.h>
#include "device_id.h"
#include "discovery.h"
#include "job.h"
#include "resource.h"
#include "vendor/qrcodegen/qrcodegen.h"

#define APP_CREATOR 'PSyn'
#define APP_STATE 1
#ifdef PALMSYNCTHING_EMULATOR_TEST
#define SETTINGS_PREF 101
#define IDENTITY_PREF 102
#else
#define SETTINGS_PREF 1
#define IDENTITY_PREF 2
#endif
#define LEGACY_PREF_VERSION 2
#define PREF_VERSION 3
#define MAX_CARDS 4
#define DEVICE_QR_VERSION 4
#define PEER_FILE "/PALMSYNC.TXT"
#define PEER_FILE_HEADER "PalmSyncthing Peer 1"
#define PEER_FILE_MAX 128
#define MAX_DISCOVERED_PEERS 6

typedef struct {
    Char address[22];
    Char folder[SYNC_FOLDER_MAX + 1];
    Char peer[81];
    Boolean bound;
    StorageBinding binding;
    UInt8 bindingScope[16];
} LegacyPrefs;

typedef struct {
    Char id[SYNC_FOLDER_MAX + 1];
    Char destination[STORAGE_DEST_MAX + 1];
    Boolean bound;
    StorageBinding binding;
    UInt8 bindingScope[16];
} FolderPrefs;

typedef struct {
    Char address[22];
    Char peer[81];
    UInt16 count;
    FolderPrefs folders[SYNC_MAX_FOLDERS];
} AppPrefs;

typedef struct {
    AppPrefs prefs;
    SyncIdentity identity;
    UInt8 deviceQr[qrcodegen_BUFFER_LEN_FOR_VERSION(DEVICE_QR_VERSION)];
    SyncSettings settings;
    SyncJob *job;
    SyncRandom pairingRandom;
    PalmTlsStylusSample *stylusSamples;
    MemHandle stylusArmlet;
    NativeFuncType *readStylus;
    UInt16 stylusCount, stylusPoints, stylusStrokeStart;
    Boolean stylusDown;
    Boolean stylusPoll;
    Coord stylusX, stylusY;
    Boolean discoveryLoaded, discoveryOpen, discoveryListening;
    UInt16 discoveryNet;
    NetSocketRef discoverySocket;
    UInt32 discoveryStart;
    const Char *discoveryStatus;
    UInt16 discoveryCount;
    DiscoveryPeer discovered[MAX_DISCOVERED_PEERS];
    Char discoveryRows[MAX_DISCOVERED_PEERS][32];
    Char *discoveryChoices[MAX_DISCOVERED_PEERS];
    SyncFolder queue[SYNC_MAX_FOLDERS];
    Char status[152];
    Char report[224];
    Char peerName[64];
    Char lastFile[STORAGE_PATH_MAX + 1];
    Boolean completed, redraw, importedPeer;
    UInt16 tab, activeFolder, endFolder;
    UInt16 batchDone, batchFailed;
    Boolean batch, stopped, foldersFinished;
    Int16 selectedFolder, editingFolder;
    UInt16 chosenCard;
    Char folderRows[SYNC_MAX_FOLDERS][32];
    Char *folderChoices[SYNC_MAX_FOLDERS];
    Char folderStatus[SYNC_MAX_FOLDERS][152];
    Char folderReport[SYNC_MAX_FOLDERS][224];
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

static MemHandle FieldText(const Char *value)
{
    UInt16 len = StrLen(value) + 1;
    MemHandle handle = MemHandleNew(len);
    if (handle == NULL) return NULL;
    MemMove(MemHandleLock(handle), value, len);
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

static void FormatDeviceField(const UInt8 *digest, Char display[DEVICE_ID_TEXT_SIZE])
{
    device_id_format(digest, display);
    display[23] = '\n';
    display[47] = '\n';
}

static void ShowDeviceId(UInt16 field, const UInt8 *digest)
{
    Char display[DEVICE_ID_TEXT_SIZE];
    FormatDeviceField(digest, display);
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

static void LoadPrefs(App *app)
{
    UInt16 size = sizeof(app->prefs);
    Int16 version = PrefGetAppPreferences(APP_CREATOR, SETTINGS_PREF, &app->prefs, &size, true);
    if (version == PREF_VERSION && size == sizeof(app->prefs) && app->prefs.count <= SYNC_MAX_FOLDERS)
        return;

    MemSet(&app->prefs, sizeof(app->prefs), 0);
    if (version != LEGACY_PREF_VERSION) return;
    LegacyPrefs old;
    size = sizeof(old);
    if (PrefGetAppPreferences(APP_CREATOR, SETTINGS_PREF, &old, &size, true)
        != LEGACY_PREF_VERSION || size != sizeof(old)) return;
    Copy(app->prefs.address, old.address, sizeof(app->prefs.address));
    Copy(app->prefs.peer, old.peer, sizeof(app->prefs.peer));
    if (old.folder[0]) {
        FolderPrefs *folder = &app->prefs.folders[0];
        app->prefs.count = 1;
        Copy(folder->id, old.folder, sizeof(folder->id));
        Copy(folder->destination, STORAGE_LEGACY_DEST, sizeof(folder->destination));
        folder->bound = old.bound;
        MemMove(&folder->binding, &old.binding, sizeof(folder->binding));
        MemMove(folder->bindingScope, old.bindingScope, sizeof(folder->bindingScope));
    }
    SavePrefs(app);
}

static void ReadFields(App *app, FormType *form)
{
    FieldType *address = FrmGetObjectPtr(form, FrmGetObjectIndex(form, AddressField));
    FieldType *peer = FrmGetObjectPtr(form, FrmGetObjectIndex(form, PeerField));
    Copy(app->prefs.address, FldGetTextPtr(address), sizeof(app->prefs.address));
    Copy(app->prefs.peer, FldGetTextPtr(peer), sizeof(app->prefs.peer));
}

static const Char *LoadPeer(App *app)
{
    uint32_t address;
    uint16_t port;
    if (!peer_parse_address(app->prefs.address, &address, &port))
        return "Enter an IPv4 address in Options > Settings.";
    app->settings.address = address;
    app->settings.port = port;
    if (!device_id_parse(app->prefs.peer, app->settings.peer) ||
        MemCmp(app->settings.peer, app->identity.fingerprint, 32) == 0)
        return "Enter the desktop Device ID in Settings.";
    return NULL;
}

static void ShowNotice(const Char *message)
{
    FrmCustomAlert(SetupAlert, message, "", "");
}

static Boolean FillPeer(const Char *address, const UInt8 digest[32])
{
    Char display[DEVICE_ID_TEXT_SIZE];
    FormatDeviceField(digest, display);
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

static const Char *ReadPeerFile(Char text[PEER_FILE_MAX + 1])
{
    UInt16 cards[MAX_CARDS];
    UInt16 count = storage_list_cards(cards, MAX_CARDS);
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
    const Char *error = ReadPeerFile(text);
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
    if (StrLen(address) >= sizeof(app->prefs.address) || !peer_parse_address(address, &ip, &port)) {
        ShowNotice("PALMSYNC.TXT needs an IPv4 address and optional port.");
        return;
    }
    if (!device_id_parse(peer, digest) || MemCmp(digest, app->identity.fingerprint, 32) == 0) {
        ShowNotice("PALMSYNC.TXT needs the desktop's Device ID.");
        return;
    }

    if (FillPeer(address, digest)) app->importedPeer = true;
}

static void BindingScope(const App *app, const Char *id, UInt8 digest[32])
{
    Sha256 scope;
    sha256_init(&scope);
    sha256_update(&scope, app->identity.fingerprint, sizeof(app->identity.fingerprint));
    sha256_update(&scope, app->settings.peer, sizeof(app->settings.peer));
    sha256_update(&scope, id, StrLen(id));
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
    CtlSetEnabled(Object(CardTrigger), app->cardCount != 0);
    Int16 selected = noListSelection;
    for (UInt16 i = 0; i < app->cardCount; ++i)
        if (app->cardRefs[i] == app->chosenCard) selected = i;
    if (selected == noListSelection) app->chosenCard = vfsInvalidVolRef;
    LstSetSelection(Object(CardList), selected);
    const Char *label = app->cardCount ? "Choose card" : "No card";
    if (app->editingFolder >= 0 && app->prefs.folders[app->editingFolder].bound)
        label = "Saved card";
    if (selected != noListSelection) label = app->cardLabels[selected];
    CtlSetLabel(Object(CardTrigger), label);
}

static Boolean EnsureIdentity(App *app)
{
    if (app->identity.certificateLength) return true;
    const Char *message = sync_generate_identity(&app->identity);
    if (message) {
        ShowNotice(message);
        return false;
    }

    PrefSetAppPreferences(APP_CREATOR, IDENTITY_PREF, LEGACY_PREF_VERSION,
        &app->identity, sizeof(app->identity), false);
    if (FrmGetActiveFormID() == SettingsForm) ShowIdentity(app);
    return true;
}

static Boolean SaveFolder(App *app)
{
    FolderPrefs *original = app->editingFolder >= 0 ?
        &app->prefs.folders[app->editingFolder] : NULL;
    FolderPrefs folder;
    MemSet(&folder, sizeof(folder), 0);
    if (original) {
        MemMove(&folder, original, sizeof(folder));
    } else {
        Copy(folder.id, FldGetTextPtr(Object(FolderField)), sizeof(folder.id));
        if (!folder.id[0]) {
            ShowNotice("Enter the Folder ID shown by Syncthing.");
            return false;
        }
        for (UInt16 i = 0; i < app->prefs.count; ++i) {
            if (StrCompare(folder.id, app->prefs.folders[i].id) == 0) {
                ShowNotice("This Folder ID is already configured.");
                return false;
            }
        }
    }
    Copy(folder.destination, FldGetTextPtr(Object(DestinationField)), sizeof(folder.destination));
    if (!storage_destination_valid(folder.destination)) {
        ShowNotice("Enter a name for one directory at the top of the card.");
        return false;
    }
    const Char *message = LoadPeer(app);
    if (message) {
        ShowNotice(message);
        return false;
    }
    if (!EnsureIdentity(app)) return false;
    if (MemCmp(app->settings.peer, app->identity.fingerprint, 32) == 0) {
        ShowNotice("Enter the desktop Device ID.");
        return false;
    }
    UInt8 scope[32];
    BindingScope(app, folder.id, scope);
    if (app->chosenCard != vfsInvalidVolRef) {
        StorageResult result = storage_bind(app->chosenCard, folder.destination, scope, &folder.binding);
        if (result != storageOk) {
            ShowNotice(storage_error_text(result));
            return false;
        }
        folder.bound = true;
        MemMove(folder.bindingScope, scope, sizeof(folder.bindingScope));
    } else if (!original || !original->bound ||
               StrCompare(original->destination, folder.destination) != 0 ||
               MemCmp(original->bindingScope, scope, sizeof(folder.bindingScope)) != 0) {
        ShowNotice("Choose the SD card for this destination.");
        return false;
    }

    if (original) {
        MemMove(original, &folder, sizeof(folder));
        app->selectedFolder = app->editingFolder;
    } else {
        app->selectedFolder = app->prefs.count;
        MemMove(&app->prefs.folders[app->prefs.count++], &folder, sizeof(folder));
    }
    app->folderStatus[app->selectedFolder][0] = 0;
    app->folderReport[app->selectedFolder][0] = 0;
    SavePrefs(app);
    return true;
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

static void DrawFolders(const App *app)
{
    if (!app->prefs.count) {
        TextLine("No folders configured", 5, 65, 150, boldFont);
        TextLine("Tap Add to enter a shared Folder ID.", 5, 81, 150, stdFont);
        return;
    }
    if (app->selectedFolder < 0) return;
    const FolderPrefs *folder = &app->prefs.folders[app->selectedFolder];
    Char path[STORAGE_ROOT_MAX + 1];
    StrPrintF(path, "/%s", folder->destination);
    TextLine(path, 5, 113, 150, boldFont);
    const Char *status = app->folderStatus[app->selectedFolder];
    if (app->job && app->activeFolder == (UInt16)app->selectedFolder) status = app->status;
    if (!*status) status = folder->bound ? "Ready to sync" : "Choose an SD card";
    const Char *end = StrChr(status, '\n');
    FntSetFont(stdFont);
    WinDrawTruncChars(status, end ? (Int16)(end - status) : (Int16)StrLen(status),
                      5, 126, 150);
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
    SyncProgress progress;
    MemSet(&progress, sizeof(progress), 0);
    if (app->job) sync_progress(app->job, &progress);
    app->paintTick = now;
    app->redraw = false;

    RectangleType content = app->tab == FoldersTab ?
        (RectangleType){{3, 112}, {154, 27}} : (RectangleType){{3, 33}, {154, 106}};
    if (app->tab == FoldersTab && !app->prefs.count)
        content = (RectangleType){{3, 53}, {154, 86}};
    Boolean locked = WinScreenLock(winLockCopy) != NULL;
    WinPushDrawState();
    WinSetBackColor(UIColorGetTableEntryIndex(UIFormFill));
    WinSetTextColor(UIColorGetTableEntryIndex(UIFieldText));
    WinEraseRectangle(&content, 0);
    if (app->tab == DevicesTab) {
        DrawDevices(app, &progress);
        goto done;
    }

    if (app->tab == FoldersTab) {
        FntSetFont(stdFont);
        DrawFolders(app);
        goto done;
    }
    Char text[72];
    if (app->batch) {
        StrPrintF(text, "Folder %u of %u", app->activeFolder + 1, app->endFolder);
        TextLine(text, 5, 42, 82, boldFont);
    } else {
        TextLine("Sync progress", 5, 42, 82, boldFont);
    }
    if (app->prefs.count)
        TextLine(app->prefs.folders[app->activeFolder].id, 87, 42, 68, stdFont);

    UInt16 percent = app->completed ? 100 : 0;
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
            if (newline)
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
    ShowObject(form, AddFolderButton, false);
    ShowObject(form, EditFolderButton, false);
    ShowObject(form, FolderDetailsButton, false);
    RectangleType content = {{3, 33}, {154, 106}};
    WinEraseRectangle(&content, 0);
    if (folders) {
        for (UInt16 i = 0; i < app->prefs.count; ++i) {
            const Char *id = app->prefs.folders[i].id;
            Copy(app->folderRows[i], id, sizeof(app->folderRows[i]));
            if (StrLen(id) >= sizeof(app->folderRows[i]))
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
        ShowObject(form, SyncFolderButton, idle && selected);
        ShowObject(form, SyncAllButton, idle && app->prefs.count > 0);
    } else if (dashboard) {
        ShowObject(form, SyncButton, idle);
        ShowObject(form, DetailsButton, idle && app->report[0]);
    }
    ShowObject(form, StopButton, !idle);
    if (locked) WinScreenUnlock();
}

static void RecordFolderResult(App *app)
{
    Copy(app->folderStatus[app->activeFolder], app->status,
         sizeof(app->folderStatus[app->activeFolder]));
    Copy(app->folderReport[app->activeFolder], app->report,
         sizeof(app->folderReport[app->activeFolder]));
    if (app->completed) ++app->batchDone;
    else ++app->batchFailed;
}

static void FinishBatch(App *app)
{
    if (!app->batch) return;
    Char status[152];
    if (app->stopped) {
        StrPrintF(status, "Sync stopped.\n%u of %u folders finished", app->batchDone, app->endFolder);
    } else if (app->foldersFinished) {
        StrPrintF(status, "Sync All finished.\n%u finished, %u failed", app->batchDone, app->batchFailed);
    } else {
        StrPrintF(status, "Sync All interrupted.\n%u finished, %u failed", app->batchDone, app->batchFailed);
    }
    app->completed = app->foldersFinished && !app->batchFailed && !app->stopped;
    app->report[0] = 0;
    SetStatus(app, status);
    app->batch = false;
}

static void BeginSync(App *app, Int16 folder)
{
    if (app->job) return;
    app->completed = false;
    app->report[0] = 0;
    app->lastFile[0] = 0;
    const Char *message = LoadPeer(app);
    if (!message && !app->identity.certificateLength)
        message = "Create My Device ID in Settings.";
    if (!message && !app->prefs.count)
        message = "Add a shared Folder ID in Folders.";
    if (message) {
        SetStatus(app, message);
        return;
    }
    app->batch = folder < 0 && app->prefs.count > 1;
    app->stopped = app->foldersFinished = false;
    app->batchDone = app->batchFailed = 0;
    app->activeFolder = folder < 0 ? 0 : (UInt16)folder;
    app->endFolder = folder < 0 ? app->prefs.count : (UInt16)(folder + 1);
    UInt16 count = app->endFolder - app->activeFolder;
    for (UInt16 i = 0; i < count; ++i) {
        const FolderPrefs *config = &app->prefs.folders[app->activeFolder + i];
        UInt8 scope[32];
        BindingScope(app, config->id, scope);
        app->queue[i].id = config->id;
        app->queue[i].destination = config->destination;
        app->queue[i].binding = config->bound &&
            MemCmp(config->bindingScope, scope, sizeof(config->bindingScope)) == 0 ?
            &config->binding : NULL;
    }
    if (count == 1 && !app->queue[0].binding) {
        SetStatus(app, "Choose this folder's SD card in Folders.");
        RecordFolderResult(app);
        return;
    }
    app->job = sync_start(&app->settings, &app->identity, app->queue, count, &message);
    if (!app->job) {
        app->batch = false;
        SetStatus(app, message);
        return;
    }
    SetStatus(app, "Connecting...");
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
        if (event->data.menu.itemID != SettingsMenuItem) return false;
        if (app->job) {
            ShowNotice("Stop sync before changing settings.");
        } else {
            FrmGotoForm(SettingsForm);
        }
        return true;
    case lstSelectEvent:
        if (event->data.lstSelect.listID != FolderList) return false;
        app->selectedFolder = event->data.lstSelect.selection;
        ShowObject(FrmGetActiveForm(), FolderDetailsButton,
            app->selectedFolder >= 0 && app->folderStatus[app->selectedFolder][0]);
        app->redraw = true;
        return true;
    case ctlSelectEvent:
        switch (event->data.ctlSelect.controlID) {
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
                app->selectedFolder : noListSelection);
            app->tab = SyncTab;
            FrmSetControlGroupSelection(FrmGetActiveForm(), 1, SyncTab);
            UpdateControls(app);
            DrawDashboard(app);
            return true;
        case AddFolderButton:
            if (app->prefs.count >= SYNC_MAX_FOLDERS) {
                ShowNotice("This Palm can configure up to eight folders.");
                return true;
            }
            app->editingFolder = noListSelection;
            app->chosenCard = vfsInvalidVolRef;
            FrmGotoForm(FolderForm);
            return true;
        case EditFolderButton:
            if (app->selectedFolder < 0) return true;
            app->editingFolder = app->selectedFolder;
            app->chosenCard = vfsInvalidVolRef;
            FrmGotoForm(FolderForm);
            return true;
        case StopButton:
            if (app->job) {
                app->stopped = true;
                sync_stop(app->job);
            }
            return true;
        case FolderDetailsButton: {
            if (app->selectedFolder < 0) return true;
            const Char *report = app->folderReport[app->selectedFolder];
            FrmCustomAlert(ReportAlert, *report ? report : app->folderStatus[app->selectedFolder], "", "");
            return true;
        }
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

static void ShowIdentityQr(App *app)
{
    if (!EnsureIdentity(app)) return;
    Char id[DEVICE_ID_TEXT_SIZE];
    UInt8 scratch[qrcodegen_BUFFER_LEN_FOR_VERSION(DEVICE_QR_VERSION)];
    device_id_format(app->identity.fingerprint, id);
    if (!qrcodegen_encodeText(id, scratch, app->deviceQr, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, DEVICE_QR_VERSION,
                              qrcodegen_Mask_AUTO, false)) {
        ShowNotice("Could not generate the Device ID QR code.");
        return;
    }
    FrmPopupForm(IdentityQrForm);
}

static void DrawIdentityQr(const App *app)
{
    enum { moduleSize = 3, quietZone = 4 };
    Coord size = qrcodegen_getSize(app->deviceQr);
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
            if (qrcodegen_getModule(app->deviceQr, x, y)) {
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
    RectangleType status = {{4, 115}, {152, 24}};
    Boolean enough = app->stylusPoints >= PALM_TLS_STYLUS_POINTS;
    WinEraseRectangle(&status, 0);
    WinPushDrawState();
    DrawBar(117, Ratio(app->stylusPoints, PALM_TLS_STYLUS_POINTS, 100), false, 0);
    WinPopDrawState();
    const Char *hint = enough ? (app->stylusDown ? "Lift the stylus." : "Ready to use seed.") :
        "Keep drawing.";
    WinDrawChars(hint, StrLen(hint), 5, 127);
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
    WinDrawChars(status, StrLen(status), 5, 113);
    if (app->discoveryStatus && !app->discoveryCount) {
        const Char *hint = "Check the LAN and peer settings.";
        WinDrawChars(hint, StrLen(hint), 5, 125);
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
        !discovery_parse(packet, count, sender.addr, &peer) ||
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
    device_id_format(peer.id, id);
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
        FormatDeviceField(peer->id, id);
        if (FrmCustomAlert(DiscoveryConfirm, id, "", "") == 0) {
            StopDiscovery(app);
            FrmReturnToForm(SettingsForm);
            if (FillPeer(peer->address, peer->id)) app->importedPeer = true;
        }
        return true;
    }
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
        app->importedPeer = false;
        SetField(AddressField, app->prefs.address);
        UInt8 peer[32];
        if (device_id_parse(app->prefs.peer, peer)) ShowDeviceId(PeerField, peer);
        else SetField(PeerField, app->prefs.peer);
        ShowIdentity(app);
        return true;
    }
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case ctlSelectEvent:
        if (event->data.ctlSelect.controlID == SettingsDoneButton) {
            ReadFields(app, FrmGetActiveForm());
            SavePrefs(app);
            app->peerName[0] = 0;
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

static Boolean FolderEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent:
        if (app->editingFolder >= 0) {
            FieldType *field = Object(FolderField);
            FieldAttrType attributes;
            FldGetAttributes(field, &attributes);
            attributes.editable = false;
            FldSetAttributes(field, &attributes);
            const FolderPrefs *folder = &app->prefs.folders[app->editingFolder];
            SetField(FolderField, folder->id);
            SetField(DestinationField, folder->destination);
        }
        ShowCards(app);
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case frmUpdateEvent:
        ShowCards(app);
        FrmDrawForm(FrmGetActiveForm());
        return true;
    case popSelectEvent: {
        if (event->data.popSelect.controlID != CardTrigger) return false;
        Int16 item = event->data.popSelect.selection;
        if (item >= 0 && (UInt16)item < app->cardCount) {
            app->chosenCard = app->cardRefs[item];
            CtlSetLabel(Object(CardTrigger), app->cardLabels[item]);
        }
        return true;
    }
    case ctlSelectEvent:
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

static Boolean FormEvent(EventPtr event)
{
    UInt32 state;
    if (FtrGet(APP_CREATOR, APP_STATE, &state) != errNone) return false;
    App *app = (App *)state;
    switch (FrmGetActiveFormID()) {
    case SettingsForm: return SettingsEvent(app, event);
    case StylusForm: return StylusEvent(app, event);
    case DiscoveryForm: return DiscoveryEvent(app, event);
    case IdentityQrForm: return IdentityQrEvent(app, event);
    case FolderForm: return FolderEvent(app, event);
    default: return MainEvent(app, event);
    }
}

static Err CardNotify(SysNotifyParamType *event)
{
    App *app = event->userDataP;
    if (event->notifyType == sysNotifyVolumeUnmountedEvent) {
        UInt16 volume = (UInt16)(UInt32)event->notifyDetailsP;
        if (app->job) sync_card_removed(app->job, volume);
        if (app->chosenCard == volume) app->chosenCard = vfsInvalidVolRef;
    }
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
        Int32 timeout = sync_event_timeout(app->job);
        if (app->discoveryListening) timeout = 5;
        if (app->stylusDown && app->stylusPoll) timeout = 1;
        EvtGetEvent(&event, timeout);
#ifdef PALMSYNCTHING_BENCHMARK
        if (app->job) sync_benchmark_event_wait(app->job, TimGetTicks() - waitStarted);
#endif
        if (event.eType == appStopEvent) break;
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
        if (app->job) {
            Char status[152];
            EvtResetAutoOffTimer();
            Boolean running = sync_step(app->job);
            sync_status(app->job, status);
            if (!app->foldersFinished && StrCompare(status, app->status) != 0)
                SetStatus(app, status);
            if (!app->foldersFinished && (!running || sync_folder_finished(app->job))) {
                SyncProgress progress;
                sync_progress(app->job, &progress);
                if (progress.peerName[0])
                    Copy(app->peerName, progress.peerName, sizeof(app->peerName));
                Copy(app->lastFile, progress.lastDownloaded, sizeof(app->lastFile));
                app->completed = progress.completed;
                if (!sync_report(app->job, app->report)) app->report[0] = 0;
                RecordFolderResult(app);
                if (running) {
                    sync_next_folder(app->job);
                    app->foldersFinished = app->activeFolder + 1 == app->endFolder;
                    if (!app->foldersFinished) {
                        ++app->activeFolder;
                        app->completed = false;
                        app->lastFile[0] = 0;
                        SetStatus(app, "Opening shared folder...");
                    }
                } else if (app->batch) {
                    for (UInt16 i = app->activeFolder + 1; i < app->endFolder; ++i) {
                        Copy(app->folderStatus[i], app->stopped ? "Stopped." : "Sync interrupted.",
                             sizeof(app->folderStatus[i]));
                        app->folderReport[i][0] = 0;
                    }
                }
                app->redraw = true;
            }
            if (!running) {
                sync_free(app->job);
                app->job = NULL;
                if (app->foldersFinished && !app->batch)
                    SetStatus(app, app->folderStatus[app->activeFolder]);
                FinishBatch(app);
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
    LoadPrefs(app);
    app->tab = SyncTab;
    app->selectedFolder = app->prefs.count ? 0 : noListSelection;
    UInt16 size = sizeof(app->identity);
    if (PrefGetAppPreferences(APP_CREATOR, IDENTITY_PREF, &app->identity, &size, false)
            != LEGACY_PREF_VERSION || size != sizeof(app->identity) ||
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
        SetStatus(app, app->prefs.count ? "Tap Sync All when ready." :
            app->prefs.peer[0] ? "Add a folder in the Folders tab." :
            "Open Options > Settings to get started.");
        FrmGotoForm(MainForm);
        EventLoop(app);
        FormType *settings = FrmGetFormPtr(SettingsForm);
        if (settings && !app->importedPeer) {
            ReadFields(app, settings);
            SavePrefs(app);
        }
        if (app->job) sync_free(app->job);
        StopDiscovery(app);
        ClearStylusSamples(app);
        sync_close_random(&app->pairingRandom);
        FrmCloseAllForms();
        FtrUnregister(APP_CREATOR, APP_STATE);
    }
    if (mount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeMountedEvent, sysNotifyNormalPriority);
    if (unmount) SysNotifyUnregister(cardNo, db, sysNotifyVolumeUnmountedEvent, sysNotifyNormalPriority);
    MemSet(&app->identity, sizeof(app->identity), 0);
    MemPtrFree(app);
    return errNone;
}
