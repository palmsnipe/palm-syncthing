#include <UIColor.h>
#include "app.h"
#include "device_id.h"
#include "resource.h"

static void DrawConnectionState(Coord y, Boolean connected, Boolean connecting)
{
    const Coord x = 145;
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
        WinDrawLine(x + 2, y + 4, x + 5, y + 4);
    }
}

static void DrawDevices(const App *app, const SyncProgress *progress, DashboardText *TextLine)
{
    if (!app->prefs.peerCount) {
        TextLine("No paired devices", 5, 56, 150, boldFont);
        TextLine("Tap Add to find a peer.", 5, 72, 150, stdFont);
        return;
    }
    for (UInt16 i = 0; i < app->prefs.peerCount; ++i) {
        Boolean active = app->job && app->activePeer == i;
        Boolean live = app->presence && app->presencePeer == i + 1;
        DrawConnectionState(54 + 11 * i,
            (active && progress->authenticated) || (live && app->presenceConnected), active || live);
    }
    if (app->selectedPeer >= 0 && app->selectedPeer < (Int16)app->prefs.peerCount) {
        UInt32 seen = app->peerLastConnected[app->selectedPeer];
        if (SelectedPresence(app) && app->presenceError[0]) {
            TextLine(app->presenceError, 5, 128, 150, stdFont);
        } else if (seen) {
            DateTimeType stamp;
            Char time[timeStringLength];
            Char label[32];
            TimSecondsToDateTime(seen, &stamp);
            TimeToAscii(stamp.hour, stamp.minute,
                        (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
            StrPrintF(label, "Last connected: %s", time);
            TextLine(label, 5, 128, 150, stdFont);
        } else {
            TextLine("No connection this session", 5, 128, 150, stdFont);
        }
    }
}

static void DrawFolders(const App *app, DashboardText *TextLine)
{
    if (!app->prefs.count) {
        TextLine("No folders configured", 5, 65, 150, boldFont);
        TextLine("Tap Add to enter a shared Folder ID.", 5, 81, 150, stdFont);
        return;
    }
    if (app->selectedFolder < 0) return;
    const FolderPrefs *folder = &app->prefs.folders[app->selectedFolder];
    Char path[STORAGE_ROOT_MAX + 11];
    if (folder->peer < app->prefs.peerCount) {
        Char id[DEVICE_ID_TEXT_SIZE];
        device_id_format(app->prefs.peers[folder->peer].id, id);
        id[7] = 0;
        StrPrintF(path, "%s /%s", id, folder->saved.destination);
    } else {
        StrPrintF(path, "/%s", folder->saved.destination);
    }
    TextLine(path, 5, 111, 150, boldFont);
    const FolderOptions *options = &app->prefs.folderOptions[app->selectedFolder];
    const Char *status = app->folderStatus[app->selectedFolder];
    if (app->job && app->activeFolder == (UInt16)app->selectedFolder) status = app->status;
    if (!*status) status = folder->saved.bound ? "Ready to sync" : "Choose an SD card";
    const Char *end = StrChr(status, '\n');
    FntSetFont(stdFont);
    WinDrawTruncChars(status, end ? (Int16)(end - status) : (Int16)StrLen(status),
                      5, 121, 150);
    if (options->lastSuccess) {
        DateTimeType stamp;
        Char date[dateStringLength], time[timeStringLength], label[64];
        TimSecondsToDateTime(options->lastSuccess, &stamp);
        DateToAscii(stamp.month, stamp.day, stamp.year,
                    (DateFormatType)PrefGetPreference(prefDateFormat), date);
        TimeToAscii(stamp.hour, stamp.minute, (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
        StrPrintF(label, "Last OK: %s %s", date, time);
        TextLine(label, 5, 131, 150, stdFont);
    }
}

static void DrawAutoSyncSchedule(const App *app, DashboardText *TextLine)
{
    if (!app->presencePeer || app->job || app->autoSyncPaused) return;
    for (UInt16 i = 0; i < app->prefs.count; ++i) {
        if ((UInt16)(app->prefs.folders[i].peer + 1) != app->presencePeer ||
            !app->prefs.folders[i].saved.bound || app->prefs.folderOptions[i].manualOnly ||
            app->prefs.folderOptions[i].direction == SYNC_PREVIEW)
            continue;
        if (!app->presenceConnected) {
            TextLine("Auto sync waiting for peer", 5, 128, 150, stdFont);
        } else if (app->autoSyncWait) {
            DateTimeType when;
            Char time[timeStringLength], label[45];
            TimSecondsToDateTime(app->autoSyncSince + AUTO_SYNC_INTERVAL, &when);
            TimeToAscii(when.hour, when.minute,
                        (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
            if (app->prefs.folderOptions[i].direction != SYNC_SEND_RECEIVE) continue;
            StrPrintF(label, "Next Palm scan: %s", time);
            TextLine(label, 5, 128, 150, stdFont);
        }
        return;
    }
}

void dashboard_draw(App *app, const SyncProgress *progress, DashboardText *TextLine,
                    DashboardBar *DrawBar, DashboardRatio *Ratio, DashboardName *FolderName)
{
    UInt32 now = TimGetTicks();
    app->paintTick = now;
    app->redraw = false;

    RectangleType content = app->tab == FoldersTab ?
        (RectangleType){{3, 110}, {154, 30}} : (RectangleType){{3, 33}, {154, 107}};
    if (app->tab == FoldersTab && !app->prefs.count)
        content = (RectangleType){{3, 53}, {154, 86}};
    Boolean locked = WinScreenLock(winLockCopy) != NULL;
    RectangleType clip;
    WinGetClip(&clip);
    WinPushDrawState();
    WinSetBackColor(UIColorGetTableEntryIndex(UIFormFill));
    WinSetTextColor(UIColorGetTableEntryIndex(UIFieldText));
    if (app->tab == DevicesTab) {
        if (app->prefs.peerCount) {
            RectangleType badges = {{139, 53}, {18, 74}};
            RectangleType notes = {{3, 127}, {154, 13}};
            WinEraseRectangle(&badges, 0);
            WinEraseRectangle(&notes, 0);
        } else {
            RectangleType empty = {{3, 53}, {154, 87}};
            WinEraseRectangle(&empty, 0);
        }
        DrawDevices(app, progress, TextLine);
        goto done;
    }
    /* Keep dashboard text and progress inside the area above the buttons. */
    WinClipRectangle(&content);
    WinSetClip(&content);
    WinEraseRectangle(&content, 0);

    if (app->tab == FoldersTab) {
        FntSetFont(stdFont);
        DrawFolders(app, TextLine);
        goto done;
    }
    Char text[72];
    if (app->batch) {
        UInt16 position = app->nextFolder < app->endFolder ? app->nextFolder + 1 : app->endFolder;
        StrPrintF(text, "Folder %u of %u", position, app->endFolder);
        TextLine(text, 5, 42, 82, boldFont);
    } else {
        TextLine(app->autoSync ? "Auto sync" : "Sync progress", 5, 42, 82, boldFont);
    }
    if (app->prefs.count)
        TextLine(FolderName(app, app->activeFolder), 87, 42, 68, stdFont);

    UInt16 percent = app->completed ? 100 : 0;
    if (progress->scanning) {
        StrPrintF(text, "%lu Palm files scanned", progress->scannedFiles);
    } else if (app->job && progress->hasTotal) {
        if (progress->total) {
            uint64_t units = (uint64_t)progress->checked * 100;
            if (progress->transferring && progress->fileSize)
                units += Ratio(progress->fileBytes, progress->fileSize, 100);
            percent = (UInt16)(units / progress->total);
        } else {
            percent = 100;
        }
        StrPrintF(text, "%lu of %lu entries", progress->checked, progress->total);
    } else if (app->completed) {
        StrCopy(text, "100% complete");
    } else {
        StrCopy(text, app->job ? "Preparing sync" : "Ready to sync");
    }
    TextLine(text, 5, 58, 150, stdFont);
    DrawBar(73, percent, app->job && (progress->scanning || !progress->hasTotal), now);

    const Char *status = progress->scanning ? "Scanning Palm files..." : app->status;
    const Char *newline = StrChr(status, '\n');
    FntSetFont(stdFont);
    WinDrawTruncChars(status, newline ? (Int16)(newline - status) : (Int16)StrLen(status),
                      5, 92, 150);

    if (progress->file && *progress->file) {
        TextLine(progress->file, 5, 108, 149, boldFont);
        if (progress->transferring) {
            UInt16 filePercent = progress->fileSize ?
                Ratio(progress->fileBytes, progress->fileSize, 100) : 100;
            if (progress->fileSize < 1024) {
                StrPrintF(text, "%lu / %lu bytes  (%u%%)",
                    progress->fileBytes, progress->fileSize, filePercent);
            } else {
                StrPrintF(text, "%lu / %lu KiB  (%u%%)",
                    progress->fileBytes / 1024, (progress->fileSize + 1023) / 1024, filePercent);
            }
            TextLine(text, 5, 123, 150, stdFont);
        } else if (!progress->scanning) {
            TextLine("Checking the SD copy", 5, 123, 150, stdFont);
        }
    } else {
        const Char *recent = progress->lastDownloaded && progress->lastDownloaded[0] ?
            progress->lastDownloaded : app->lastFile;
        if (*recent) {
            if (newline)
                TextLine(newline + 1, 5, 106, 150, stdFont);
            TextLine(recent, 5, 117, 150, stdFont);
        } else if (newline && status != newline + 1) {
            TextLine(newline + 1, 5, 108, 150, stdFont);
        }
    }
    DrawAutoSyncSchedule(app, TextLine);
done:
    WinSetClip(&clip);
    WinPopDrawState();
    if (locked) WinScreenUnlock();
}
