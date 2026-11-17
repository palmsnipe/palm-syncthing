#include <UIColor.h>
#include <stddef.h>
#include "app.h"
#include "resource.h"

#ifdef PALMSYNCTHING_EMULATOR_TEST
#define HISTORY_PREF 106
#define SCHEDULE_PREF 107
#else
#define HISTORY_PREF 6
#define SCHEDULE_PREF 7
#endif
#define ACTIVITY_PREF_VERSION 1
#define SCHEDULE_PREF_VERSION 2
#define SCHEDULE_ALARM_REF 'PSch'
#define HISTORY_PAGE_SIZE 5

static const UInt16 intervals[] = {1, 5, 15, 30, 60, 120, 240};
static const Char *ResultLabel(UInt8 result)
{
    switch (result) {
    case syncResultComplete: return "OK";
    case syncResultPartial: return "Partial";
    case syncResultFailed: return "Failed";
    default: return "Stopped";
    }
}

static void *FormObject(UInt16 id)
{
    FormType *form = FrmGetActiveForm();
    return FrmGetObjectPtr(form, FrmGetObjectIndex(form, id));
}

static void ReadSchedule(SyncSchedule *schedule)
{
    UInt16 size = sizeof(*schedule);
    MemSet(schedule, size, 0);
    Int16 version = PrefGetAppPreferences(APP_CREATOR, SCHEDULE_PREF, schedule, &size, true);
    Boolean legacy = version == 1 && size == offsetof(SyncSchedule, qualifiedRandomOnly);
    if ((!legacy && (version != SCHEDULE_PREF_VERSION || size != sizeof(*schedule))) ||
        !schedule->minutes || schedule->minutes > 240) {
        *schedule = (SyncSchedule){.minutes = 15};
    }
}

static Err FindApp(UInt16 *card, LocalID *db)
{
    DmSearchStateType search;
    return DmGetNextDatabaseByTypeCreator(true, &search, sysFileTApplication,
                                         APP_CREATOR, true, card, db);
}

static Err SetAlarm(SyncSchedule *schedule, UInt32 when)
{
    UInt16 card;
    LocalID db;
    Err error = FindApp(&card, &db);
    if (error == errNone) error = AlmSetAlarm(card, db, SCHEDULE_ALARM_REF, when, false);
    if (error == errNone) schedule->next = when;
    return error;
}

static void SaveSchedule(const SyncSchedule *schedule)
{
    PrefSetAppPreferences(APP_CREATOR, SCHEDULE_PREF, SCHEDULE_PREF_VERSION,
                          schedule, sizeof(*schedule), true);
}

void activity_allow_stylus_seed(App *app, Boolean allowed)
{
    app->schedule.qualifiedRandomOnly = !allowed;
    SaveSchedule(&app->schedule);
}

void activity_load(App *app)
{
    UInt16 size = sizeof(app->history);
    if (PrefGetAppPreferences(APP_CREATOR, HISTORY_PREF, &app->history, &size, true) !=
            ACTIVITY_PREF_VERSION || size != sizeof(app->history) ||
            app->history.count > SYNC_HISTORY_LIMIT)
        app->history.count = 0;
    ReadSchedule(&app->schedule);
    if (!app->schedule.enabled) return;
    UInt32 now = TimGetSeconds();
    if (app->schedule.next <= now) {
        app->schedule.pending = true;
        (void)SetAlarm(&app->schedule, now + (UInt32)app->schedule.minutes * 60);
        SaveSchedule(&app->schedule);
    }
    app->scheduleDue = app->schedule.pending;
}

void activity_alarm(App *app, UInt16 command, SysAlarmTriggeredParamType *alarm)
{
    SyncSchedule schedule;
    ReadSchedule(&schedule);
    if (alarm) alarm->purgeAlarm = true;
    if (!schedule.enabled) return;
    UInt32 now = TimGetSeconds();
    if (command != sysAppLaunchCmdAlarmTriggered) {
        UInt32 next = command == sysAppLaunchCmdTimeChange ?
            now + (UInt32)schedule.minutes * 60 :
            (!schedule.pending && schedule.next > now) ? schedule.next : now + 5;
        if (SetAlarm(&schedule, next) == errNone) {
            SaveSchedule(&schedule);
            if (app) app->schedule = schedule;
        }
        return;
    }
    if (!alarm || alarm->ref != SCHEDULE_ALARM_REF || alarm->alarmSeconds != schedule.next)
        return;

    /* Keep the request across a reset before the awakened app finishes. */
    schedule.pending = true;
    (void)SetAlarm(&schedule, now + (UInt32)schedule.minutes * 60);
    SaveSchedule(&schedule);
    if (app) {
        app->schedule = schedule;
        if (!app->scheduledRun) {
            app->scheduleDue = true;
            EvtWakeup();
        }
        return;
    }
    UInt16 card;
    LocalID db;
    if (FindApp(&card, &db) == errNone)
        SysUIAppSwitch(card, db, sysAppLaunchCmdNormalLaunch, NULL);
}

void activity_finish(App *app, SyncResult result)
{
    SyncHistoryEntry *run = &app->historyRun;
    if (!run->started) return;
    run->result = result;
    UInt16 count = app->history.count;
    if (count == SYNC_HISTORY_LIMIT) --count;
    MemMove(app->history.entries + 1, app->history.entries, count * sizeof(*run));
    app->history.entries[0] = *run;
    app->history.count = count + 1;
    PrefSetAppPreferences(APP_CREATOR, HISTORY_PREF, ACTIVITY_PREF_VERSION,
                          &app->history, sizeof(app->history), true);
    if (run->scheduled && app->schedule.pending) {
        app->schedule.pending = false;
        SaveSchedule(&app->schedule);
    }
    run->started = 0;
    if (FrmGetActiveFormID() == HistoryForm) FrmUpdateForm(HistoryForm, frmRedrawUpdateCode);
}

static void PhaseSwatch(Coord x, Coord y, Coord width, UInt16 phase)
{
    static const RGBColorType colors[] = {{0, 49, 81, 137}, {0, 139, 111, 170},
                                         {0, 192, 116, 25}, {0, 12, 112, 82}};
    if (!width) return;
    RectangleType rect = {{x, y}, {width, 5}};
    WinSetForeColor(WinRGBToIndex(&colors[phase]));
    WinDrawRectangle(&rect, 0);
}

static void DrawHistory(const App *app)
{
    FrmDrawForm(FrmGetActiveForm());
    WinPushDrawState();
    WinSetForeColor(UIColorGetTableEntryIndex(UIObjectFrame));
    FntSetFont(stdFont);
    static const Char legend[][9] = {"Connect", "Index", "Check", "Transfer"};
    static const Coord left[] = {5, 47, 79, 110};
    for (UInt16 phase = 0; phase < syncPhaseCount; ++phase) {
        PhaseSwatch(left[phase], 19, 6, phase);
        WinDrawChars(legend[phase], StrLen(legend[phase]), left[phase] + 8, 16);
    }

    UInt16 first = app->historyPage * HISTORY_PAGE_SIZE;
    CtlSetEnabled(FormObject(HistoryNewerButton), first != 0);
    CtlSetEnabled(FormObject(HistoryOlderButton), first + HISTORY_PAGE_SIZE < app->history.count);
    static const Char empty[] = "No syncs recorded yet.";
    if (!app->history.count) WinDrawChars(empty, sizeof(empty) - 1, 5, 42);
    for (UInt16 row = 0; row < HISTORY_PAGE_SIZE && first + row < app->history.count; ++row) {
        const SyncHistoryEntry *entry = &app->history.entries[first + row];
        Coord y = 33 + row * 21;
        UInt32 total = 0;
        for (UInt16 phase = 0; phase < syncPhaseCount; ++phase) total += entry->ticks[phase];
        UInt16 hz = entry->ticksPerSecond ? entry->ticksPerSecond : 100;
        DateTimeType stamp;
        Char time[timeStringLength], info[56], duration[21];
        TimSecondsToDateTime(entry->started, &stamp);
        TimeToAscii(stamp.hour, stamp.minute, (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
        StrPrintF(info, "%u/%u %s %s%s", (UInt16)stamp.month, (UInt16)stamp.day, time,
                  ResultLabel(entry->result), entry->scheduled ? " Auto" : "");
        StrPrintF(duration, "%lu.%lus", total / hz, ((total % hz) * 10UL) / hz);
        Coord width = FntCharsWidth(duration, StrLen(duration));
        WinDrawTruncChars(info, StrLen(info), 5, y, 147 - width);
        WinDrawChars(duration, StrLen(duration), 155 - width, y);
        if (total) {
            UInt32 sum = 0;
            Coord x = 5;
            for (UInt16 phase = 0; phase < syncPhaseCount; ++phase) {
                sum += entry->ticks[phase];
                Coord next = 5 + (Coord)(((uint64_t)sum * 150) / total);
                PhaseSwatch(x, y + 12, next - x, phase);
                x = next;
            }
        } else {
            RectangleType emptyBar = {{5, y + 12}, {150, 5}};
            WinSetForeColor(UIColorGetTableEntryIndex(UIObjectFrame));
            WinDrawRectangleFrame(simpleFrame, &emptyBar);
        }
    }
    WinPopDrawState();
}

static void DrawSchedule(const SyncSchedule *schedule)
{
    if (!schedule->enabled || !schedule->next) return;
    DateTimeType stamp;
    Char date[dateStringLength], time[timeStringLength], text[58];
    TimSecondsToDateTime(schedule->next, &stamp);
    DateToAscii(stamp.month, stamp.day, stamp.year,
                (DateFormatType)PrefGetPreference(prefDateFormat), date);
    TimeToAscii(stamp.hour, stamp.minute, (TimeFormatType)PrefGetPreference(prefTimeFormat), time);
    StrPrintF(text, "Next run: %s %s", date, time);
    WinDrawTruncChars(text, StrLen(text), 5, 64, 150);
}

static Boolean ScheduleEvent(App *app, EventPtr event)
{
    switch (event->eType) {
    case frmOpenEvent: {
        UInt16 selection = 2;
        for (UInt16 i = 0; i < sizeof(intervals) / sizeof(intervals[0]); ++i)
            if (intervals[i] == app->schedule.minutes) selection = i;
        CtlSetValue(FormObject(ScheduleEnableCheckbox), app->schedule.enabled);
        LstSetSelection(FormObject(ScheduleIntervalList), selection);
        CtlSetLabel(FormObject(ScheduleIntervalTrigger),
                    LstGetSelectionText(FormObject(ScheduleIntervalList), selection));
        FrmDrawForm(FrmGetActiveForm());
        DrawSchedule(&app->schedule);
        return true;
    }
    case frmUpdateEvent:
        FrmDrawForm(FrmGetActiveForm());
        DrawSchedule(&app->schedule);
        return true;
    case popSelectEvent:
        if (event->data.popSelect.controlID != ScheduleIntervalTrigger) return false;
        CtlSetLabel(FormObject(ScheduleIntervalTrigger),
            LstGetSelectionText(FormObject(ScheduleIntervalList), event->data.popSelect.selection));
        return true;
    case ctlSelectEvent:
        switch (event->data.ctlSelect.controlID) {
        case ScheduleSaveButton: {
            Int16 selection = LstGetSelection(FormObject(ScheduleIntervalList));
            if (selection < 0 || (UInt16)selection >= sizeof(intervals) / sizeof(intervals[0]))
                return true;
            SyncSchedule schedule = {.minutes = intervals[selection],
                .enabled = CtlGetValue(FormObject(ScheduleEnableCheckbox)) != 0,
                .qualifiedRandomOnly = app->schedule.qualifiedRandomOnly};
            UInt32 next = schedule.enabled ? TimGetSeconds() + (UInt32)schedule.minutes * 60 : 0;
            if (SetAlarm(&schedule, next) != errNone) {
                FrmCustomAlert(SetupAlert, "Could not set the sync alarm.", "", "");
                return true;
            }
            SaveSchedule(&schedule);
            app->schedule = schedule;
            app->scheduleDue = false;
            FrmGotoForm(MainForm);
            return true;
        }
        case ScheduleCancelButton:
            FrmGotoForm(MainForm);
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

Boolean activity_form(App *app, EventPtr event)
{
    if (FrmGetActiveFormID() == ScheduleForm) return ScheduleEvent(app, event);
    switch (event->eType) {
    case frmOpenEvent:
    case frmUpdateEvent:
        DrawHistory(app);
        return true;
    case ctlSelectEvent:
        switch (event->data.ctlSelect.controlID) {
        case HistoryNewerButton:
            if (app->historyPage) --app->historyPage;
            break;
        case HistoryOlderButton:
            if ((app->historyPage + 1) * HISTORY_PAGE_SIZE < app->history.count) ++app->historyPage;
            break;
        case HistoryBackButton:
            FrmGotoForm(MainForm);
            return true;
        default: return false;
        }
        DrawHistory(app);
        return true;
    default: return false;
    }
}
