// SPDX-FileCopyrightText: 2026 Kalendar contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "engine.h"

#include "googleclient.h"

#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/OccurrenceIterator>
#include <KCalendarCore/Todo>
#include <KLocalizedString>

#include <QBitArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QNetworkAccessManager>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimeZone>
#include <QTimer>
#include <QUuid>

#include <algorithm>

using namespace Qt::StringLiterals;
using KCalendarCore::Event;

namespace
{
const QString LocalAccountId = u"local"_s;
const QString SystemAccountId = u"system"_s;
/// Marks an event that stands for a to-do.
const QByteArray TodoProperty = "X-KALENDAR-TODO";
/// Where in a calendar an entry of a calendar file of the system is kept.
const QLatin1StringView SystemHref("system:");

QString newId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool isBar(const Occurrence &occurrence)
{
    return occurrence.allDay || occurrence.firstDay != occurrence.lastDay;
}

Event::Ptr masterOf(const Event::List &events)
{
    for (const Event::Ptr &event : events) {
        if (!event->hasRecurrenceId()) {
            return event;
        }
    }
    return {};
}

/// Whether these stand for a to-do of a calendar of the system.
bool isTodo(const Event::List &events)
{
    return std::any_of(events.cbegin(), events.cend(), [](const Event::Ptr &event) {
        return !event->nonKDECustomProperty(TodoProperty).isEmpty();
    });
}

/// How an event repeats, as one of the choices offered when editing.
QString repeatKind(const Event::Ptr &event)
{
    if (!event->recurs()) {
        return u"none"_s;
    }
    const KCalendarCore::Recurrence *recurrence = event->recurrence();
    const bool plain = recurrence->rRules().size() == 1 && recurrence->frequency() == 1 && recurrence->duration() == -1;
    if (plain) {
        switch (recurrence->recurrenceType()) {
        case KCalendarCore::Recurrence::rDaily:
            return u"daily"_s;
        case KCalendarCore::Recurrence::rWeekly: {
            // "Every week" means: on the weekday it starts on.
            const QBitArray days = recurrence->days();
            const int weekday = event->dtStart().date().dayOfWeek();
            if (days.count(true) == 0 || (days.count(true) == 1 && days.testBit(weekday - 1))) {
                return u"weekly"_s;
            }
            break;
        }
        case KCalendarCore::Recurrence::rMonthlyDay:
            if (recurrence->monthDays().size() <= 1) {
                return u"monthly"_s;
            }
            break;
        case KCalendarCore::Recurrence::rYearlyMonth:
            if (recurrence->yearMonths().size() <= 1 && recurrence->yearDates().size() <= 1) {
                return u"yearly"_s;
            }
            break;
        default:
            break;
        }
    }
    return u"custom"_s;
}
}

Engine::Engine(QObject *parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
{
}

Engine::~Engine() = default;

QString Engine::errorString() const
{
    return m_db.errorString();
}

void Engine::setAuthProvider(const AuthProvider &provider)
{
    m_auth = provider;
}

void Engine::setUndoPeriod(int milliseconds)
{
    m_undoPeriod = milliseconds;
}

const QList<QColor> &Engine::colors()
{
    // Calendar colours are data, like the ones servers send; they are not
    // part of the colour scheme.
    static const QList<QColor> palette{
        QColor(0x3d, 0xae, 0xe9),
        QColor(0x27, 0xae, 0x60),
        QColor(0xf6, 0x74, 0x00),
        QColor(0x9b, 0x59, 0xb6),
        QColor(0xda, 0x44, 0x53),
        QColor(0x16, 0xa0, 0x85),
        QColor(0xc9, 0xa0, 0x00),
        QColor(0x7f, 0x8c, 0x8d),
    };
    return palette;
}

QColor Engine::defaultColor(int index)
{
    return colors().at(index % colors().size());
}

QColor Engine::unusedColor() const
{
    for (const QColor &color : colors()) {
        const bool used = std::any_of(m_collections.cbegin(), m_collections.cend(), [&](const Collection &collection) {
            return collection.color == color;
        });
        if (!used) {
            return color;
        }
    }
    return defaultColor(m_collections.size());
}

void Engine::nameAccounts()
{
    // Named anew at every start, so that the names follow the language.
    for (Account &account : m_accounts) {
        if (account.type == Account::Local) {
            account.name = i18nc("@title the account for calendars kept on this system only", "Local Calendars");
        } else if (account.type == Account::System) {
            account.name = i18nc("@title the account for the calendars that other programs of this system keep", "System Calendars");
        }
    }
}

bool Engine::open(const QString &path)
{
    if (!m_db.open(path)) {
        return false;
    }
    m_accounts = m_db.accounts();
    nameAccounts();
    m_collections = m_db.collections();
    if (!account(LocalAccountId)) {
        Account local;
        local.id = LocalAccountId;
        local.type = Account::Local;
        m_accounts.prepend(local);
        nameAccounts();
        m_db.saveAccount(local);

        Collection personal;
        personal.id = newId();
        personal.accountId = LocalAccountId;
        personal.url = QUrl(u"local:personal"_s);
        personal.name = i18nc("@title name of the calendar that exists from the start", "Personal");
        personal.color = defaultColor(0);
        m_collections.prepend(personal);
        m_db.saveCollection(personal);
    }
    load();
    // What was deleted on this system just before the last quit is cleared
    // away now; for servers, the first synchronization does the same.
    const QList<Collection> collections = m_collections;
    for (const Collection &collection : collections) {
        if (collection.accountId == LocalAccountId || collection.accountId == SystemAccountId) {
            push(collection.id);
        }
    }
    // The system's calendar files may have changed while Kalendar did not run.
    readSystemCalendars();
    return true;
}

void Engine::load()
{
    for (const Collection &collection : std::as_const(m_collections)) {
        State &state = m_state[collection.id];
        state.calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
        const QList<ItemRecord> items = m_db.items(collection.id);
        for (const ItemRecord &item : items) {
            setItem(collection.id, item.href, item.etag, item.ics, item.dirty, false);
        }
    }
}

const QList<Account> &Engine::accounts() const
{
    return m_accounts;
}

const QList<Collection> &Engine::collections() const
{
    return m_collections;
}

const Account *Engine::account(const QString &id) const
{
    const auto it = std::find_if(m_accounts.cbegin(), m_accounts.cend(), [&](const Account &account) {
        return account.id == id;
    });
    return it == m_accounts.cend() ? nullptr : &*it;
}

const Collection *Engine::collection(const QString &id) const
{
    return const_cast<Engine *>(this)->findCollection(id);
}

Collection *Engine::findCollection(const QString &id)
{
    const auto it = std::find_if(m_collections.begin(), m_collections.end(), [&](const Collection &collection) {
        return collection.id == id;
    });
    return it == m_collections.end() ? nullptr : &*it;
}

QString Engine::accountError(const QString &accountId) const
{
    if (m_errors.contains(accountId)) {
        return m_errors.value(accountId);
    }
    // The server answers, but did not take everything.
    for (const Collection &collection : m_collections) {
        const auto state = m_state.constFind(collection.id);
        if (collection.accountId == accountId && state != m_state.cend() && !state->unsent.isEmpty()) {
            return state->unsent;
        }
    }
    return {};
}

void Engine::setAccountError(const QString &accountId, const QString &error)
{
    if (m_errors.value(accountId) == error) {
        return;
    }
    if (error.isEmpty()) {
        m_errors.remove(accountId);
    } else {
        m_errors.insert(accountId, error);
    }
    Q_EMIT errorsChanged();
}

CalendarClient *Engine::clientFor(const Account &account, const QByteArray &authorization)
{
    CalendarClient *&client = m_clients[account.id];
    if (!client && account.type == Account::Google) {
        client = new GoogleClient(m_network, this);
    } else if (!client) {
        client = new DavClient(m_network, this);
    }
    client->setAuthorization(authorization);
    return client;
}

// Accounts and calendars

void Engine::discover(const QUrl &address, const QByteArray &authorization, const std::function<void(const Discovery &)> &done)
{
    auto *client = new DavClient(m_network, this);
    client->setAuthorization(authorization);
    client->discover(address, [client, done](const Discovery &discovery) {
        client->deleteLater();
        done(discovery);
    });
}

void Engine::discoverGoogle(const QUrl &api, const QByteArray &authorization, const std::function<void(const Discovery &)> &done)
{
    auto *client = new GoogleClient(m_network, this);
    client->setAuthorization(authorization);
    client->listCalendars(api, [client, api, done](const DavReply &reply, const QList<CalendarInfo> &calendars) {
        client->deleteLater();
        Discovery discovery;
        discovery.home = api;
        discovery.calendars = calendars;
        if (!reply.ok) {
            discovery.error = reply.error;
        } else if (calendars.isEmpty()) {
            discovery.error = i18nc("@info", "The account has no calendars.");
        }
        done(discovery);
    });
}

QString Engine::addAccount(Account account, const QList<CalendarInfo> &calendars)
{
    if (account.id.isEmpty()) {
        account.id = newId();
    }
    m_accounts.append(account);
    m_db.saveAccount(account);
    reconcile(account.id, calendars);
    Q_EMIT accountsChanged();
    syncAccount(account.id);
    return account.id;
}

void Engine::removeAccount(const QString &id)
{
    // The calendars of this system are not the user's to remove here.
    const Account *found = account(id);
    if (!found || found->type == Account::Local || found->type == Account::System) {
        return;
    }
    eraseAccount(id);
}

void Engine::eraseAccount(const QString &id)
{
    for (const Collection &collection : std::as_const(m_collections)) {
        if (collection.accountId == id) {
            m_state.remove(collection.id);
        }
    }
    m_collections.removeIf([&](const Collection &collection) {
        return collection.accountId == id;
    });
    m_accounts.removeIf([&](const Account &account) {
        return account.id == id;
    });
    m_db.removeAccount(id);
    if (CalendarClient *client = m_clients.take(id)) {
        client->deleteLater();
    }
    m_errors.remove(id);
    if (m_syncing.remove(id)) {
        Q_EMIT syncingChanged();
    }
    Q_EMIT accountsChanged();
    Q_EMIT collectionsChanged();
    Q_EMIT errorsChanged();
    Q_EMIT eventsChanged();
}

void Engine::setCollectionEnabled(const QString &id, bool enabled)
{
    Collection *found = findCollection(id);
    if (!found || found->enabled == enabled) {
        return;
    }
    found->enabled = enabled;
    m_db.saveCollection(*found);
    Q_EMIT collectionsChanged();
    Q_EMIT eventsChanged();
}

QString Engine::localNameProblem(const QString &name, const QString &id) const
{
    if (name.isEmpty()) {
        return i18nc("@info", "The calendar needs a name.");
    }
    // Where events are put, a name is all that tells them apart.
    const bool taken = std::any_of(m_collections.cbegin(), m_collections.cend(), [&](const Collection &collection) {
        return collection.accountId == LocalAccountId && collection.id != id && collection.name.compare(name, Qt::CaseInsensitive) == 0;
    });
    return taken ? i18nc("@info %1 is the name of a calendar", "There is a local calendar named “%1” already.", name) : QString();
}

QString Engine::addLocalCalendar(const QString &name, const QColor &color, QString *id)
{
    const QString wanted = name.simplified();
    const QString problem = localNameProblem(wanted);
    if (!problem.isEmpty()) {
        return problem;
    }
    Collection collection;
    collection.id = newId();
    collection.accountId = LocalAccountId;
    collection.url = QUrl(u"local:"_s + collection.id);
    collection.name = wanted;
    collection.color = color.isValid() ? color : unusedColor();
    m_collections.append(collection);
    m_db.saveCollection(collection);
    m_state[collection.id].calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
    if (id) {
        *id = collection.id;
    }
    Q_EMIT collectionsChanged();
    return {};
}

QString Engine::renameLocalCalendar(const QString &id, const QString &name)
{
    Collection *found = findCollection(id);
    if (!found) {
        return i18nc("@info", "The calendar no longer exists.");
    }
    if (found->accountId != LocalAccountId) {
        return i18nc("@info", "The calendar “%1” is named where it comes from.", found->name);
    }
    const QString wanted = name.simplified();
    const QString problem = localNameProblem(wanted, id);
    if (!problem.isEmpty() || found->name == wanted) {
        return problem;
    }
    found->name = wanted;
    m_db.saveCollection(*found);
    Q_EMIT collectionsChanged();
    // Each event says which calendar it is in.
    Q_EMIT eventsChanged();
    return {};
}

bool Engine::isRemovable(const QString &id) const
{
    const Collection *found = collection(id);
    return found && found->accountId == LocalAccountId
        && std::any_of(m_collections.cbegin(), m_collections.cend(), [&](const Collection &other) {
               return other.accountId == LocalAccountId && other.id != id;
           });
}

bool Engine::removeLocalCalendar(const QString &id)
{
    if (!isRemovable(id)) {
        return false;
    }
    m_state.remove(id);
    m_collections.removeIf([&](const Collection &collection) {
        return collection.id == id;
    });
    m_db.removeCollection(id);
    Q_EMIT collectionsChanged();
    Q_EMIT eventsChanged();
    return true;
}

int Engine::eventCount(const QString &id) const
{
    const auto state = m_state.constFind(id);
    return state == m_state.cend() ? 0 : int(std::count_if(state->items.cbegin(), state->items.cend(), [](const Item &item) {
        return item.shown;
    }));
}

void Engine::reconcile(const QString &accountId, const QList<CalendarInfo> &calendars)
{
    bool changed = false;
    int count = 0;
    for (const Collection &collection : std::as_const(m_collections)) {
        count += collection.accountId == accountId;
    }
    for (const CalendarInfo &info : calendars) {
        const auto it = std::find_if(m_collections.begin(), m_collections.end(), [&](const Collection &collection) {
            return collection.accountId == accountId && collection.url == info.url;
        });
        if (it == m_collections.end()) {
            Collection collection;
            collection.id = newId();
            collection.accountId = accountId;
            collection.url = info.url;
            collection.name = info.name;
            // Colours start after the one of the calendar on this system.
            collection.color = info.color.isValid() ? info.color : defaultColor(++count);
            collection.readOnly = info.readOnly;
            m_collections.append(collection);
            m_db.saveCollection(collection);
            State &state = m_state[collection.id];
            state.calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
                changed = true;
        } else if (it->name != info.name || it->readOnly != info.readOnly || (info.color.isValid() && it->color != info.color)) {
            it->name = info.name;
            it->readOnly = info.readOnly;
            if (info.color.isValid()) {
                it->color = info.color;
            }
            m_db.saveCollection(*it);
            changed = true;
        }
    }
    // Calendars that are gone from the server go here too.
    QStringList gone;
    for (const Collection &collection : std::as_const(m_collections)) {
        const bool listed = std::any_of(calendars.cbegin(), calendars.cend(), [&](const CalendarInfo &info) {
            return info.url == collection.url;
        });
        if (collection.accountId == accountId && !listed) {
            gone.append(collection.id);
        }
    }
    for (const QString &id : std::as_const(gone)) {
        m_state.remove(id);
        m_db.removeCollection(id);
        m_collections.removeIf([&](const Collection &collection) {
            return collection.id == id;
        });
        changed = true;
    }
    if (changed) {
        Q_EMIT collectionsChanged();
        Q_EMIT eventsChanged();
    }
}

// Events in memory

Event::List Engine::parse(const QByteArray &ics)
{
    const auto calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
    KCalendarCore::ICalFormat format;
    if (!format.fromRawString(calendar, ics)) {
        return {};
    }
    Event::List events;
    const Event::List parsed = calendar->rawEvents();
    for (const Event::Ptr &event : parsed) {
        events.append(Event::Ptr(event->clone()));
    }
    return events;
}

QByteArray Engine::serialize(const Event::List &events)
{
    const auto calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
    // The event itself first, then the exceptions to its repetition.
    for (const bool exceptions : {false, true}) {
        for (const Event::Ptr &event : events) {
            if (event->hasRecurrenceId() == exceptions) {
                calendar->addIncidence(Event::Ptr(event->clone()));
            }
        }
    }
    return KCalendarCore::ICalFormat().toString(calendar.staticCast<KCalendarCore::Calendar>()).toUtf8();
}

void Engine::setItem(const QString &collectionId, const QString &href, const QString &etag, const QByteArray &ics, int dirty, bool store)
{
    State &state = m_state[collectionId];
    Item &item = state.items[href];
    for (const bool exceptions : {true, false}) {
        for (const Event::Ptr &event : std::as_const(item.events)) {
            if (item.shown && event->hasRecurrenceId() == exceptions) {
                state.calendar->deleteIncidence(event);
            }
        }
    }
    for (const Event::Ptr &event : std::as_const(item.events)) {
        state.hrefByUid.remove(event->uid());
    }
    item.shown = dirty != ItemRecord::Deleted;
    item.etag = etag;
    if (item.ics != ics || item.events.isEmpty()) {
        item.ics = ics;
        item.events = parse(ics);
    }
    item.dirty = dirty;
    for (const bool exceptions : {false, true}) {
        for (const Event::Ptr &event : std::as_const(item.events)) {
            if (item.shown && event->hasRecurrenceId() == exceptions) {
                state.calendar->addIncidence(event);
            }
        }
    }
    for (const Event::Ptr &event : std::as_const(item.events)) {
        state.hrefByUid.insert(event->uid(), href);
        if (event->recurs() && event->dtEnd().isValid()) {
            state.longestRepeating = std::max<qint64>(state.longestRepeating, event->dtStart().daysTo(event->dtEnd()) + 1);
        }
    }
    if (store) {
        m_db.saveItem({collectionId, href, etag, ics, dirty});
    }
}

void Engine::dropItem(const QString &collectionId, const QString &href)
{
    State &state = m_state[collectionId];
    const Item item = state.items.take(href);
    for (const bool exceptions : {true, false}) {
        for (const Event::Ptr &event : item.events) {
            if (item.shown && event->hasRecurrenceId() == exceptions) {
                state.calendar->deleteIncidence(event);
            }
        }
    }
    for (const Event::Ptr &event : item.events) {
        state.hrefByUid.remove(event->uid());
    }
    state.held.remove(href);
    m_db.removeItem(collectionId, href);
}

QList<Occurrence> Engine::occurrences(const QDate &from, const QDate &to) const
{
    QList<Occurrence> result;
    const QDateTime rangeStart(from, QTime(0, 0));
    const QDateTime rangeEnd(to, QTime(23, 59, 59, 999));
    for (const Collection &collection : m_collections) {
        if (!collection.enabled) {
            continue;
        }
        const auto state = m_state.constFind(collection.id);
        if (state == m_state.cend()) {
            continue;
        }
        // Appearances of repeating events are only found by their start, so the
        // search begins early enough for the longest of them to reach into the range.
        KCalendarCore::OccurrenceIterator it(*state->calendar, rangeStart.addDays(-state->longestRepeating), rangeEnd);
        while (it.hasNext()) {
            it.next();
            const Event::Ptr event = it.incidence().dynamicCast<Event>();
            if (!event) {
                continue;
            }
            Occurrence occurrence;
            occurrence.event = event;
            occurrence.collectionId = collection.id;
            occurrence.href = state->hrefByUid.value(event->uid());
            occurrence.allDay = event->allDay();
            const QDateTime start = it.occurrenceStartDate();
            QDateTime end = it.occurrenceEndDate();
            if (!end.isValid() || end < start) {
                end = start;
            }
            if (occurrence.allDay) {
                occurrence.start = QDateTime(start.date(), QTime(0, 0));
                occurrence.end = QDateTime(end.date(), QTime(0, 0));
                occurrence.firstDay = start.date();
                occurrence.lastDay = end.date();
            } else {
                occurrence.start = start.toLocalTime();
                occurrence.end = end.toLocalTime();
                occurrence.firstDay = occurrence.start.date();
                // An event that ends at midnight does not take place on the day that starts then.
                const bool endsAtMidnight = occurrence.end > occurrence.start && occurrence.end.time() == QTime(0, 0);
                occurrence.lastDay = endsAtMidnight ? occurrence.end.date().addDays(-1) : occurrence.end.date();
            }
            if (occurrence.lastDay < from || occurrence.firstDay > to) {
                continue;
            }
            result.append(occurrence);
        }
    }
    return result;
}

QVariantMap Engine::toVariant(const Occurrence &occurrence) const
{
    const Event::Ptr &event = occurrence.event;
    const Collection *found = collection(occurrence.collectionId);
    const Event::Ptr master = event->hasRecurrenceId() ? masterOf(m_state.value(occurrence.collectionId).items.value(occurrence.href).events) : event;
    const QString summary = event->summary().trimmed();
    const bool todo = !event->nonKDECustomProperty(TodoProperty).isEmpty();
    return {
        {u"key"_s, QString(occurrence.href + u'#' + QString::number(occurrence.start.toMSecsSinceEpoch()))},
        {u"collectionId"_s, occurrence.collectionId},
        {u"href"_s, occurrence.href},
        {u"summary"_s, summary},
        {u"title"_s, summary.isEmpty() ? i18nc("@info shown in place of the title of an event that has none", "No Title") : summary},
        {u"location"_s, event->location()},
        {u"description"_s, event->description()},
        {u"start"_s, occurrence.start},
        // For an event that takes whole days: its last day.
        {u"end"_s, occurrence.end},
        {u"allDay"_s, occurrence.allDay},
        {u"color"_s, found ? found->color : QColor()},
        {u"calendarName"_s, found ? found->name : QString()},
        {u"accountName"_s, found && account(found->accountId) ? account(found->accountId)->name : QString()},
        // A to-do is only shown, whatever its calendar lets be done.
        {u"readOnly"_s, (found && found->readOnly) || todo},
        {u"repeats"_s, event->recurs() || event->hasRecurrenceId()},
        {u"repeat"_s, event->hasRecurrenceId() ? u"exception"_s : repeatKind(event)},
        // Which appearance of a repeating event this is.
        {u"recurrenceId"_s, event->hasRecurrenceId() ? event->recurrenceId() : QDateTime()},
        {u"slot"_s, event->hasRecurrenceId() ? event->recurrenceId() : occurrence.start},
        {u"seriesRepeats"_s, master && master->recurs()},
        // A to-do, shown when it is due.
        {u"todo"_s, todo},
    };
}

QVariantMap Engine::weekLayout(const QDate &start, int days, bool barsOnly, int maxLanes) const
{
    const QDate end = start.addDays(days - 1);
    QList<Occurrence> list = occurrences(start, end);
    if (barsOnly) {
        list.removeIf([](const Occurrence &occurrence) {
            return !isBar(occurrence);
        });
    }
    // Long events first, so that they get the upper rows and stay in one row across the week.
    std::stable_sort(list.begin(), list.end(), [](const Occurrence &a, const Occurrence &b) {
        if (isBar(a) != isBar(b)) {
            return isBar(a);
        }
        if (isBar(a)) {
            if (a.firstDay != b.firstDay) {
                return a.firstDay < b.firstDay;
            }
            if (a.lastDay != b.lastDay) {
                return a.lastDay > b.lastDay;
            }
        } else if (a.start != b.start) {
            return a.start < b.start;
        }
        return a.event->summary().localeAwareCompare(b.event->summary()) < 0;
    });

    struct Segment {
        int first;
        int last;
        int lane;
    };
    QList<Segment> segments;
    QList<QList<bool>> taken; // per lane, per day
    QList<int> lanesOfDay(days, 0);
    for (const Occurrence &occurrence : std::as_const(list)) {
        Segment segment;
        segment.first = std::max<qint64>(0, start.daysTo(occurrence.firstDay));
        segment.last = std::min<qint64>(days - 1, start.daysTo(occurrence.lastDay));
        segment.lane = 0;
        const auto fits = [&](int lane) {
            for (int day = segment.first; day <= segment.last; ++day) {
                if (taken.at(lane).at(day)) {
                    return false;
                }
            }
            return true;
        };
        while (segment.lane < taken.size() && !fits(segment.lane)) {
            ++segment.lane;
        }
        if (segment.lane == taken.size()) {
            taken.append(QList<bool>(days, false));
        }
        for (int day = segment.first; day <= segment.last; ++day) {
            taken[segment.lane][day] = true;
            lanesOfDay[day] = std::max(lanesOfDay.at(day), segment.lane + 1);
        }
        segments.append(segment);
    }

    QVariantList shown;
    QList<int> more(days, 0);
    for (int i = 0; i < segments.size(); ++i) {
        const Segment &segment = segments.at(i);
        bool visible = true;
        if (maxLanes > 0 && segment.lane >= maxLanes - 1) {
            // The last row is needed for "more" on any day that has too many.
            visible = segment.lane == maxLanes - 1;
            for (int day = segment.first; visible && day <= segment.last; ++day) {
                visible = lanesOfDay.at(day) <= maxLanes;
            }
        }
        if (!visible) {
            for (int day = segment.first; day <= segment.last; ++day) {
                ++more[day];
            }
            continue;
        }
        const Occurrence &occurrence = list.at(i);
        QVariantMap map = toVariant(occurrence);
        map.insert(u"column"_s, segment.first);
        map.insert(u"span"_s, segment.last - segment.first + 1);
        map.insert(u"lane"_s, segment.lane);
        map.insert(u"bar"_s, isBar(occurrence));
        map.insert(u"continuesBefore"_s, occurrence.firstDay < start);
        map.insert(u"continuesAfter"_s, occurrence.lastDay > end);
        shown.append(map);
    }
    QVariantList moreList;
    for (const int count : std::as_const(more)) {
        moreList.append(count);
    }
    const int lanes = maxLanes > 0 ? std::min<int>(maxLanes, taken.size()) : taken.size();
    return {{u"segments"_s, shown}, {u"more"_s, moreList}, {u"lanes"_s, lanes}};
}

QVariantList Engine::dayLayout(const QDate &day) const
{
    QList<Occurrence> list = occurrences(day, day);
    list.removeIf(isBar);
    std::stable_sort(list.begin(), list.end(), [](const Occurrence &a, const Occurrence &b) {
        return a.start != b.start ? a.start < b.start : a.end > b.end;
    });

    struct Block {
        int start;
        int end;
        int column = 0;
        int columns = 1;
    };
    // Short events are drawn at least this long, so they must be kept apart as if they were.
    constexpr int MinimumMinutes = 30;
    const QDateTime midnight(day, QTime(0, 0));
    QList<Block> blocks;
    QList<int> columnEnds;
    int groupStart = 0;
    int groupEnd = 0;
    const auto closeGroup = [&](int upTo) {
        for (int i = groupStart; i < upTo; ++i) {
            blocks[i].columns = columnEnds.size();
        }
        columnEnds.clear();
        groupStart = upTo;
        groupEnd = 0;
    };
    for (const Occurrence &occurrence : std::as_const(list)) {
        Block block;
        block.start = std::clamp<qint64>(midnight.secsTo(occurrence.start) / 60, 0, 24 * 60 - MinimumMinutes);
        block.end = std::clamp<qint64>(midnight.secsTo(occurrence.end) / 60, block.start + MinimumMinutes, 24 * 60);
        if (!columnEnds.isEmpty() && block.start >= groupEnd) {
            closeGroup(blocks.size());
        }
        while (block.column < columnEnds.size() && columnEnds.at(block.column) > block.start) {
            ++block.column;
        }
        if (block.column == columnEnds.size()) {
            columnEnds.append(block.end);
        } else {
            columnEnds[block.column] = block.end;
        }
        groupEnd = std::max(groupEnd, block.end);
        blocks.append(block);
    }
    closeGroup(blocks.size());

    QVariantList result;
    for (int i = 0; i < list.size(); ++i) {
        QVariantMap map = toVariant(list.at(i));
        map.insert(u"startMinute"_s, blocks.at(i).start);
        map.insert(u"endMinute"_s, blocks.at(i).end);
        map.insert(u"column"_s, blocks.at(i).column);
        map.insert(u"columns"_s, blocks.at(i).columns);
        map.insert(u"bar"_s, false);
        result.append(map);
    }
    return result;
}

// Changing events

/// The fields of @p data:
///   collectionId          the calendar to keep the event in
///   originalCollectionId  the calendar it is in now; empty for a new event
///   href                  the event's file; empty for a new event
///   recurrenceId          set to change one exception to a repetition
///   slot                  the start of the appearance that is being edited,
///                         as it was; a repeating event is moved by as much
///                         as this appearance was moved
///   summary, location, description
///   allDay, start, end    for whole days, end is the last day
///   repeat                none, daily, weekly, monthly, yearly, or custom
///                         to leave the repetition as it is
QString Engine::saveEvent(const QVariantMap &data)
{
    const Collection *target = collection(data.value(u"collectionId"_s).toString());
    if (!target) {
        return i18nc("@info", "The calendar no longer exists. Choose another one.");
    }
    if (target->readOnly) {
        return i18nc("@info", "The calendar “%1” cannot be changed.", target->name);
    }
    const QDateTime start = data.value(u"start"_s).toDateTime();
    const QDateTime end = data.value(u"end"_s).toDateTime();
    const bool allDay = data.value(u"allDay"_s).toBool();
    if (!start.isValid() || !end.isValid() || (allDay ? end.date() < start.date() : end < start)) {
        return i18nc("@info", "The event ends before it starts.");
    }

    QString href = data.value(u"href"_s).toString();
    const QString originalCollectionId = data.value(u"originalCollectionId"_s).toString();
    Event::List events;
    Event::Ptr event;
    QString etag;
    if (!href.isEmpty() && m_state.value(originalCollectionId).items.contains(href)) {
        const Item item = m_state.value(originalCollectionId).items.value(href);
        if (isTodo(item.events)) {
            return i18nc("@info", "A to-do is only shown here. Change it in the program it is from.");
        }
        etag = item.etag;
        const QDateTime recurrenceId = data.value(u"recurrenceId"_s).toDateTime();
        for (const Event::Ptr &existing : item.events) {
            const Event::Ptr copy(existing->clone());
            events.append(copy);
            if (recurrenceId.isValid() ? (copy->hasRecurrenceId() && copy->recurrenceId() == recurrenceId) : !copy->hasRecurrenceId()) {
                event = copy;
            }
        }
    } else {
        href.clear();
    }
    if (!event) {
        events.clear();
        href.clear();
        etag.clear();
        event = Event::Ptr::create();
        event->setUid(newId());
        event->setCreated(QDateTime::currentDateTimeUtc());
        events.append(event);
    }

    event->setSummary(data.value(u"summary"_s).toString().trimmed());
    event->setLocation(data.value(u"location"_s).toString().trimmed());
    event->setDescription(data.value(u"description"_s).toString());

    // What is edited is one appearance; a repeating event as a whole moves along with it.
    const QDateTime slot = data.value(u"slot"_s).toDateTime();
    const bool series = event->recurs() && !event->hasRecurrenceId() && slot.isValid();
    const QDate oldFirstDay = event->allDay() ? event->dtStart().date() : event->dtStart().toLocalTime().date();
    const QDate slotDay = event->allDay() ? slot.date() : slot.toLocalTime().date();
    if (allDay) {
        QDate first = start.date();
        const qint64 length = start.date().daysTo(end.date());
        if (series) {
            first = oldFirstDay.addDays(slotDay.daysTo(start.date()));
        }
        event->setAllDay(true);
        event->setDtStart(QDateTime(first, QTime(0, 0)));
        event->setDtEnd(QDateTime(first.addDays(length), QTime(0, 0)));
    } else {
        QDateTime first = start.toTimeZone(QTimeZone::systemTimeZone());
        const qint64 length = start.secsTo(end);
        if (series && !event->allDay()) {
            first = event->dtStart().addSecs(slot.secsTo(start));
        } else if (series) {
            first = QDateTime(oldFirstDay.addDays(slotDay.daysTo(start.date())), start.time(), QTimeZone::systemTimeZone());
        }
        event->setAllDay(false);
        event->setDtStart(first);
        event->setDtEnd(first.addSecs(length));
    }

    const QString repeat = data.value(u"repeat"_s).toString();
    if (!event->hasRecurrenceId() && repeat != "custom"_L1 && repeat != repeatKind(event)) {
        event->recurrence()->clear();
        if (repeat == "daily"_L1) {
            event->recurrence()->setDaily(1);
        } else if (repeat == "weekly"_L1) {
            event->recurrence()->setWeekly(1);
        } else if (repeat == "monthly"_L1) {
            event->recurrence()->setMonthly(1);
        } else if (repeat == "yearly"_L1) {
            event->recurrence()->setYearly(1);
        }
    }
    event->setLastModified(QDateTime::currentDateTimeUtc());
    event->setRevision(event->revision() + 1);

    if (!href.isEmpty() && originalCollectionId != target->id) {
        // Moved to another calendar: gone from the one, new in the other.
        const Item old = m_state.value(originalCollectionId).items.value(href);
        setItem(originalCollectionId, href, old.etag, old.ics, ItemRecord::Deleted);
        push(originalCollectionId);
        href.clear();
        etag.clear();
    }
    if (href.isEmpty()) {
        href = newHref(*target, event->uid());
    }
    setItem(target->id, href, etag, serialize(events), ItemRecord::Changed);
    Q_EMIT eventsChanged();
    push(target->id);
    return {};
}

QString Engine::newHref(const Collection &target, const QString &uid) const
{
    switch (account(target.accountId)->type) {
    case Account::Local:
        return u"local:"_s + uid;
    case Account::CalDav: {
        // An event made elsewhere may be called anything; only a name of
        // letters, digits and the like is sure to make an address.
        static const QRegularExpression plain(u"^[A-Za-z0-9._@-]{1,200}$"_s);
        return DavClient::absolute(target.url, (plain.match(uid).hasMatch() ? uid : newId()) + u".ics"_s);
    }
    case Account::Google:
        return GoogleClient::hrefFor(target.url, uid);
    case Account::System:
        return SystemHref + uid;
    }
    return {};
}

// Calendar files from elsewhere

namespace
{
/// A to-do as an event at the time it is due, which is how the calendar
/// shows it; nothing for one that is done, or that is due at no time.
Event::Ptr eventOf(const KCalendarCore::Todo::Ptr &todo)
{
    if (todo->isCompleted() || todo->hasRecurrenceId()) {
        return {};
    }
    const QDateTime due = todo->hasDueDate() ? todo->dtDue() : todo->dtStart();
    if (!due.isValid()) {
        return {};
    }
    const auto event = Event::Ptr::create();
    event->setUid(todo->uid());
    event->setSummary(todo->summary());
    event->setDescription(todo->description());
    event->setLocation(todo->location());
    event->setAllDay(todo->allDay());
    event->setDtStart(due);
    event->setDtEnd(due);
    event->setCreated(todo->created());
    event->setLastModified(todo->lastModified());
    event->setNonKDECustomProperty(TodoProperty, u"1"_s);
    return event;
}

/// The events of a calendar file, those that belong together (an event and
/// the exceptions to its repetition share a UID) side by side. With
/// @p todos, also its to-dos that are open and due, each as an event.
QList<Event::List> eventsByUid(const QByteArray &ics, bool *valid = nullptr, int *others = nullptr, bool todos = false)
{
    const auto calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
    const bool parsed = KCalendarCore::ICalFormat().fromRawString(calendar, ics);
    if (valid) {
        *valid = parsed;
    }
    if (others) {
        *others = parsed ? calendar->rawTodos().size() + calendar->rawJournals().size() : 0;
    }
    QList<Event::List> result;
    if (!parsed) {
        return result;
    }
    QHash<QString, int> index;
    const Event::List events = calendar->rawEvents(KCalendarCore::EventSortStartDate);
    for (const Event::Ptr &event : events) {
        const Event::Ptr copy(event->clone());
        if (copy->uid().isEmpty()) {
            copy->setUid(newId());
        }
        const auto found = index.constFind(copy->uid());
        if (found == index.cend()) {
            index.insert(copy->uid(), result.size());
            result.append({copy});
        } else {
            result[*found].append(copy);
        }
    }
    if (todos) {
        const KCalendarCore::Todo::List all = calendar->rawTodos();
        for (const KCalendarCore::Todo::Ptr &todo : all) {
            const Event::Ptr event = eventOf(todo);
            if (!event) {
                continue;
            }
            if (event->uid().isEmpty()) {
                event->setUid(newId());
            }
            // An event of the same name comes first: there is one of a name.
            if (!index.contains(event->uid())) {
                index.insert(event->uid(), result.size());
                result.append({event});
            }
        }
    }
    return result;
}
}

CalendarFile Engine::inspect(const QByteArray &ics)
{
    CalendarFile file;
    const QList<Event::List> found = eventsByUid(ics, &file.valid, &file.others);
    for (const Event::List &events : found) {
        const Event::Ptr master = masterOf(events);
        const Event::Ptr event = master ? master : events.first();
        CalendarFile::Entry entry;
        entry.summary = event->summary().trimmed();
        entry.allDay = event->allDay();
        entry.start = entry.allDay ? QDateTime(event->dtStart().date(), QTime(0, 0)) : event->dtStart().toLocalTime();
        entry.repeats = event->recurs();
        file.events.append(entry);
    }
    std::stable_sort(file.events.begin(), file.events.end(), [](const CalendarFile::Entry &a, const CalendarFile::Entry &b) {
        return a.start < b.start;
    });
    return file;
}

QString Engine::importEvents(const QString &collectionId, const QByteArray &ics, int *imported)
{
    if (imported) {
        *imported = 0;
    }
    const Collection *target = collection(collectionId);
    if (!target) {
        return i18nc("@info", "The calendar no longer exists. Choose another one.");
    }
    if (target->readOnly) {
        return i18nc("@info", "The calendar “%1” cannot be changed.", target->name);
    }
    bool valid = false;
    const QList<Event::List> found = eventsByUid(ics, &valid);
    if (!valid) {
        return i18nc("@info", "This is not a calendar file.");
    }
    State &state = m_state[collectionId];
    // Written down together: there may be thousands.
    m_db.begin();
    for (const Event::List &events : found) {
        // An event the calendar has already is replaced by the one from the
        // file, on the server too, even if it was just deleted here.
        QString href = state.hrefByUid.value(events.first()->uid());
        const QString etag = href.isEmpty() ? QString() : state.items.value(href).etag;
        if (href.isEmpty()) {
            href = newHref(*target, events.first()->uid());
        }
        state.held.remove(href);
        setItem(collectionId, href, etag, serialize(events), ItemRecord::Changed);
    }
    m_db.commit();
    if (imported) {
        *imported = found.size();
    }
    if (!found.isEmpty()) {
        Q_EMIT eventsChanged();
        push(collectionId);
    }
    return {};
}

int Engine::deleteEvent(const QString &collectionId, const QString &href, const QDateTime &slot, bool wholeSeries)
{
    if (!m_state.contains(collectionId) || !m_state[collectionId].items.contains(href)) {
        return 0;
    }
    State &state = m_state[collectionId];
    const Item before = state.items.value(href);
    // No server would refuse it for a calendar of the system that cannot be
    // changed; and a to-do is only shown here.
    const Collection *owner = collection(collectionId);
    if (!owner || (owner->accountId == SystemAccountId && owner->readOnly) || isTodo(before.events)) {
        return 0;
    }
    const Event::Ptr master = masterOf(before.events);
    const bool whole = wholeSeries || !master || !master->recurs() || !slot.isValid();

    m_undo = Undo{++m_lastToken, collectionId, href, before, whole};
    if (whole) {
        // Gone from view at once, but the server only hears of it once it can no longer be undone.
        setItem(collectionId, href, before.etag, before.ics, ItemRecord::Deleted);
        state.held.insert(href);
        QTimer::singleShot(m_undoPeriod, this, [this, collectionId, href] {
            if (m_state.contains(collectionId)) {
                m_state[collectionId].held.remove(href);
                push(collectionId);
            }
        });
    } else {
        Event::List events;
        for (const Event::Ptr &existing : before.events) {
            if (existing->hasRecurrenceId() && existing->recurrenceId() == slot) {
                continue; // an exception for just this appearance
            }
            events.append(Event::Ptr(existing->clone()));
        }
        const Event::Ptr copy = masterOf(events);
        if (copy->allDay()) {
            copy->recurrence()->addExDate(slot.date());
        } else {
            copy->recurrence()->addExDateTime(slot.toTimeZone(copy->dtStart().timeZone()));
        }
        copy->setLastModified(QDateTime::currentDateTimeUtc());
        copy->setRevision(copy->revision() + 1);
        setItem(collectionId, href, before.etag, serialize(events), ItemRecord::Changed);
        push(collectionId);
    }
    Q_EMIT eventsChanged();
    return m_undo.token;
}

void Engine::undo(int token)
{
    if (token == 0 || m_undo.token != token || !m_state.contains(m_undo.collectionId)) {
        return;
    }
    const Undo undo = m_undo;
    m_undo = {};
    State &state = m_state[undo.collectionId];
    if (undo.wholeItem && state.held.remove(undo.href)) {
        // The server never heard of the deletion.
        setItem(undo.collectionId, undo.href, undo.before.etag, undo.before.ics, undo.before.dirty);
    } else {
        // Deleted for real by now, or changed: put back what was there.
        const QString etag = state.items.contains(undo.href) ? state.items.value(undo.href).etag : QString();
        setItem(undo.collectionId, undo.href, etag, undo.before.ics, ItemRecord::Changed);
    }
    Q_EMIT eventsChanged();
    push(undo.collectionId);
}

// The calendars of the system

namespace
{
/// Goes up when the files are read into something else than before, which
/// has every one of them read again.
const QLatin1StringView SystemReading("1:");
constexpr int SettleMilliseconds = 300;

bool startsWith(QByteArrayView line, QByteArrayView word)
{
    return line.first(std::min(line.size(), word.size())).compare(word, Qt::CaseInsensitive) == 0;
}

/// What is directly within the calendar of a calendar file: an event, a
/// to-do, a time zone.
struct Part {
    /// VEVENT, VTIMEZONE and so on.
    QByteArray kind;
    /// As it is written, its lines ending the way calendar files have it.
    QByteArray text;
    /// Of an event or a to-do, as it is written.
    QByteArray uid;
    /// Of a time zone: the line that names it.
    QByteArray zone;
};

/// Goes through a calendar file as text, without making sense of more than
/// its structure: @p part gets each part of the calendar, whole, and
/// @p other every other line, with whether it is the one that closes the
/// calendar. Nothing is lost between the two.
void scan(const QByteArray &ics, const std::function<void(const Part &)> &part, const std::function<void(QByteArrayView line, bool closes)> &other = {})
{
    // Parts are within the calendar, and may have parts of their own.
    int depth = 0;
    Part current;
    bool inUid = false;
    qsizetype position = 0;
    while (position < ics.size()) {
        qsizetype end = ics.indexOf('\n', position);
        if (end < 0) {
            end = ics.size();
        }
        QByteArrayView line(ics.constData() + position, end - position);
        position = end + 1;
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (startsWith(line, "BEGIN:") && ++depth == 2) {
            current = Part();
            current.kind = line.sliced(6).trimmed().toByteArray().toUpper();
        }
        if (depth < 2) {
            if (other && !(line.isEmpty() && position >= ics.size())) {
                other(line, depth == 1 && startsWith(line, "END:"));
            }
            if (depth == 1 && startsWith(line, "END:")) {
                depth = 0;
            }
            continue;
        }
        current.text += line;
        current.text += "\r\n";
        // A long line goes on in the next, which then starts with a blank.
        const bool goesOn = line.startsWith(' ') || line.startsWith('\t');
        if (depth == 2 && inUid && goesOn) {
            current.uid += line.sliced(1);
        } else if (depth == 2 && (startsWith(line, "UID:") || startsWith(line, "UID;"))) {
            current.uid = line.sliced(line.indexOf(':') + 1).toByteArray();
            inUid = true;
        } else {
            inUid = false;
            if (depth == 2 && startsWith(line, "TZID")) {
                current.zone = line.toByteArray();
            }
        }
        if (startsWith(line, "END:") && depth-- == 2) {
            part(current);
        }
    }
}

/// Takes the events and the time zones out of a calendar file, as they are
/// written there. A time zone that is among @p zones already is not taken
/// again.
void takeParts(const QByteArray &ics, QByteArrayList *zones, QSet<QByteArray> *zoneNames, QByteArrayList *events)
{
    scan(ics, [&](const Part &part) {
        if (part.kind == "VEVENT") {
            events->append(part.text);
        } else if (part.kind == "VTIMEZONE" && !zoneNames->contains(part.zone)) {
            zoneNames->insert(part.zone);
            zones->append(part.text);
        }
    });
}

/// A UID as it is written in a calendar file, where some characters stand
/// behind a backslash.
QByteArray written(const QString &uid)
{
    QByteArray text = uid.toUtf8();
    text.replace("\\", "\\\\").replace(";", "\\;").replace(",", "\\,").replace("\n", "\\n");
    return text;
}

/// Whether a calendar file can be written: the file, or, where there is
/// none yet, the folder it is to be in.
bool canWrite(const QString &path)
{
    const QFileInfo file(path);
    return file.exists() ? file.isFile() && file.isWritable() && QFileInfo(file.absolutePath()).isWritable() : QFileInfo(file.absolutePath()).isWritable();
}

/// The files of a calendar of the system: the file itself, or, where
/// each entry has a file of its own, those in the folder.
QStringList filesOf(const QString &path)
{
    if (!QFileInfo(path).isDir()) {
        return {path};
    }
    QStringList files;
    const QStringList names = QDir(path).entryList(QDir::Files, QDir::Name);
    for (const QString &name : names) {
        // Akonadi puts a note for people into such a folder.
        if (name != "WARNING_README.txt"_L1) {
            files.append(path + u'/' + name);
        }
    }
    return files;
}
}

void Engine::setSystemCalendars(const QList<CalendarInfo> &calendars, bool complete)
{
    QList<CalendarInfo> wanted;
    for (CalendarInfo info : calendars) {
        const bool listed = std::any_of(wanted.cbegin(), wanted.cend(), [&](const CalendarInfo &other) {
            return other.url == info.url;
        });
        if (listed || !info.url.isLocalFile()) {
            continue;
        }
        // Changed only where the system lets its calendar be changed and
        // the file can be written; a folder of files is only read. They
        // have no colour of their own.
        const QString path = info.url.toLocalFile();
        info.readOnly = info.readOnly || QFileInfo(path).isDir() || !canWrite(path);
        info.color = QColor();
        wanted.append(info);
    }
    if (!complete) {
        for (const Collection &collection : std::as_const(m_collections)) {
            const bool listed = std::any_of(wanted.cbegin(), wanted.cend(), [&](const CalendarInfo &info) {
                return info.url == collection.url;
            });
            if (collection.accountId == SystemAccountId && !listed) {
                CalendarInfo kept;
                kept.url = collection.url;
                kept.name = collection.name;
                kept.readOnly = collection.readOnly;
                wanted.append(kept);
            }
        }
    }
    if (wanted.isEmpty()) {
        // An account without calendars would only be in the way.
        if (account(SystemAccountId)) {
            eraseAccount(SystemAccountId);
            watchSystemCalendars();
        }
        return;
    }
    if (!account(SystemAccountId)) {
        Account system;
        system.id = SystemAccountId;
        system.type = Account::System;
        m_accounts.append(system);
        nameAccounts();
        m_db.saveAccount(*account(SystemAccountId));
        Q_EMIT accountsChanged();
    }
    reconcile(SystemAccountId, wanted);
    readSystemCalendars();
}

void Engine::readSystemCalendars()
{
    if (!account(SystemAccountId)) {
        return;
    }
    QStringList ids;
    for (const Collection &collection : std::as_const(m_collections)) {
        if (collection.accountId == SystemAccountId) {
            ids.append(collection.id);
        }
    }
    QString error;
    bool changed = false;
    for (const QString &id : std::as_const(ids)) {
        QString problem;
        changed = readSystemCalendar(id, &problem) || changed;
        if (error.isEmpty()) {
            error = problem;
        }
    }
    setAccountError(SystemAccountId, error);
    // Anew each time: a file that is replaced by another is no longer watched.
    watchSystemCalendars();
    if (changed) {
        Q_EMIT eventsChanged();
    }
}

bool Engine::readSystemCalendar(const QString &collectionId, QString *error)
{
    Collection *found = findCollection(collectionId);
    if (!found) {
        return false;
    }
    const QString path = found->url.toLocalFile();
    const bool folder = QFileInfo(path).isDir();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    QList<QByteArray> contents;
    const QStringList files = filesOf(path);
    for (const QString &name : files) {
        QFile file(name);
        if (!file.exists()) {
            continue; // nothing was ever put into this calendar
        }
        if (!file.open(QIODevice::ReadOnly)) {
            *error = i18nc("@info %1 is the name of a calendar, %2 the file it is kept in", "The calendar “%1” cannot be read from “%2”.", found->name, name);
            return false;
        }
        const QByteArray content = file.readAll();
        if (content.trimmed().isEmpty()) {
            if (folder) {
                continue;
            }
            // A calendar file is never empty: this one is being written
            // right now, and is looked at again when that is done.
            return false;
        }
        hash.addData(name.toUtf8());
        hash.addData(QByteArrayView("\0", 1));
        hash.addData(content);
        contents.append(content);
    }
    const QString ctag = SystemReading + QString::fromLatin1(hash.result().toHex());
    if (ctag == found->ctag) {
        return false;
    }

    QHash<QString, QByteArray> wanted;
    for (const QByteArray &content : std::as_const(contents)) {
        bool valid = false;
        const QList<Event::List> entries = eventsByUid(content, &valid, nullptr, true);
        if (!valid && !folder) {
            *error = i18nc("@info %1 is the name of a calendar, %2 the file it is kept in", "The calendar “%1” cannot be read: “%2” is not a calendar file.", found->name, path);
            return false;
        }
        for (const Event::List &events : entries) {
            wanted.insert(SystemHref + events.first()->uid(), serialize(events));
        }
    }

    State &state = m_state[collectionId];
    if (!state.calendar) {
        state.calendar = KCalendarCore::MemoryCalendar::Ptr::create(QTimeZone::systemTimeZone());
    }
    bool changed = false;
    const QStringList known = state.items.keys();
    m_db.begin();
    // What was changed here and is not in the file yet is left alone.
    for (const QString &href : known) {
        if (!wanted.contains(href) && state.items.value(href).dirty == ItemRecord::Clean) {
            dropItem(collectionId, href);
            changed = true;
        }
    }
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
        const auto item = state.items.constFind(it.key());
        if (item != state.items.cend() && item->dirty != ItemRecord::Clean) {
            continue;
        }
        if (item == state.items.cend() || item->ics != it.value()) {
            setItem(collectionId, it.key(), {}, it.value(), ItemRecord::Clean);
            changed = true;
        }
    }
    found->ctag = ctag;
    m_db.saveCollection(*found);
    m_db.commit();
    return changed;
}

bool Engine::writeSystemCalendar(const QString &collectionId, const QStringList &pending)
{
    Collection *found = findCollection(collectionId);
    if (!found) {
        return false;
    }
    State &state = m_state[collectionId];
    if (found->readOnly) {
        // It could be changed when the change was made, and cannot be now:
        // the file says what is so.
        m_db.begin();
        for (const QString &href : pending) {
            dropItem(collectionId, href);
        }
        found->ctag.clear();
        m_db.saveCollection(*found);
        m_db.commit();
        Q_EMIT notice(i18nc("@info", "The calendar “%1” cannot be changed, so the change was taken back.", found->name));
        return true;
    }
    const QString path = found->url.toLocalFile();
    const auto fail = [&](const QString &why) {
        for (const QString &href : pending) {
            state.failed.insert(href, i18nc("@info %1 is the name of a calendar, %2 says what went wrong", "The calendar “%1” could not be changed. %2", found->name, why));
        }
        return false;
    };

    // The file as it is right now: another program may have written to it
    // a moment ago, and all of that stays but the events changed here.
    QByteArray content;
    QFile file(path);
    if (file.exists()) {
        if (!file.open(QIODevice::ReadOnly)) {
            return fail(file.errorString());
        }
        content = file.readAll();
        file.close();
    }
    if (content.trimmed().isEmpty()) {
        content = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//io.github.n4n0gh//Kalendar//EN\r\nEND:VCALENDAR\r\n";
    }

    // What goes: the events changed or deleted here, as they are in the
    // file. What comes: the changed ones as they are now, with the time
    // zones they need.
    QSet<QByteArray> going;
    QByteArrayList zones;
    QSet<QByteArray> zoneNames;
    QByteArrayList events;
    for (const QString &href : pending) {
        const Item item = state.items.value(href);
        going.insert(written(item.events.isEmpty() ? href.mid(SystemHref.size()) : item.events.first()->uid()));
        if (item.dirty == ItemRecord::Changed) {
            takeParts(item.ics, &zones, &zoneNames, &events);
        }
    }
    QByteArray out;
    QSet<QByteArray> zonesThere;
    bool added = false;
    scan(
        content,
        [&](const Part &part) {
            if (part.kind == "VEVENT" && going.contains(part.uid)) {
                return;
            }
            if (part.kind == "VTIMEZONE") {
                zonesThere.insert(part.zone);
            }
            out += part.text;
        },
        [&](QByteArrayView line, bool closes) {
            if (closes && !added) {
                added = true;
                QByteArrayList needed;
                QSet<QByteArray> names = zonesThere;
                for (const QByteArray &zone : std::as_const(zones)) {
                    takeParts("BEGIN:VCALENDAR\r\n" + zone + "END:VCALENDAR\r\n", &needed, &names, nullptr);
                }
                out += needed.join() + events.join();
            }
            out += line;
            out += "\r\n";
        });
    if (!added) {
        return fail(i18nc("@info %1 is a file", "“%1” is not a calendar file.", path));
    }

    // Beside it, and then in its place: whoever reads it never reads half.
    QSaveFile save(path);
    if (!save.open(QIODevice::WriteOnly) || save.write(out) != out.size() || !save.commit()) {
        return fail(save.errorString());
    }
    m_db.begin();
    for (const QString &href : pending) {
        const Item item = state.items.value(href);
        if (item.dirty == ItemRecord::Deleted) {
            dropItem(collectionId, href);
        } else {
            setItem(collectionId, href, item.etag, item.ics, ItemRecord::Clean);
        }
    }
    m_db.commit();
    Q_EMIT systemCalendarWritten(found->url);
    // What else is in the file by now is taken over along the way.
    QString error;
    if (readSystemCalendar(collectionId, &error)) {
        Q_EMIT eventsChanged();
    }
    return true;
}

void Engine::watchSystemCalendars()
{
    QStringList wanted;
    for (const Collection &collection : std::as_const(m_collections)) {
        if (collection.accountId != SystemAccountId) {
            continue;
        }
        // The file tells when it is written to; its folder tells when it is
        // replaced by another, which is how most programs write, or made.
        const QFileInfo info(collection.url.toLocalFile());
        for (const QString &path : {info.absoluteFilePath(), info.absolutePath()}) {
            if (QFileInfo::exists(path) && !wanted.contains(path)) {
                wanted.append(path);
            }
        }
    }
    if (!m_watcher) {
        if (wanted.isEmpty()) {
            return;
        }
        m_watcher = new QFileSystemWatcher(this);
        m_settle = new QTimer(this);
        m_settle->setSingleShot(true);
        m_settle->setInterval(SettleMilliseconds);
        connect(m_settle, &QTimer::timeout, this, &Engine::readSystemCalendars);
        connect(m_watcher, &QFileSystemWatcher::fileChanged, m_settle, qOverload<>(&QTimer::start));
        connect(m_watcher, &QFileSystemWatcher::directoryChanged, m_settle, qOverload<>(&QTimer::start));
    }
    const QStringList watched = m_watcher->files() + m_watcher->directories();
    for (const QString &path : watched) {
        if (!wanted.contains(path)) {
            m_watcher->removePath(path);
        }
    }
    for (const QString &path : std::as_const(wanted)) {
        if (!watched.contains(path)) {
            m_watcher->addPath(path);
        }
    }
}

// A calendar file for other programs

namespace
{
constexpr int ExportMilliseconds = 1000;
}

QByteArray Engine::exportedCalendar() const
{
    QByteArrayList zones;
    QSet<QByteArray> zoneNames;
    QByteArrayList events;
    QSet<QString> uids;
    for (const Collection &collection : m_collections) {
        const auto state = m_state.constFind(collection.id);
        if (!collection.enabled || collection.accountId == SystemAccountId || state == m_state.cend()) {
            continue;
        }
        // In an order that stays, so that the file only changes when events do.
        QStringList hrefs = state->items.keys();
        hrefs.sort();
        for (const QString &href : std::as_const(hrefs)) {
            const Item &item = *state->items.constFind(href);
            if (!item.shown || item.events.isEmpty()) {
                continue;
            }
            // An event that is in two calendars is handed over once: other
            // programs tell events apart by their UID.
            const QString uid = item.events.first()->uid();
            if (uids.contains(uid)) {
                continue;
            }
            uids.insert(uid);
            // As they are written, which keeps what Kalendar itself does not know of.
            takeParts(item.ics, &zones, &zoneNames, &events);
        }
    }
    return "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//io.github.n4n0gh//Kalendar//EN\r\nCALSCALE:GREGORIAN\r\nX-WR-CALNAME:Kalendar\r\n" + zones.join()
        + events.join() + "END:VCALENDAR\r\n";
}

bool Engine::setExportFile(const QString &path)
{
    m_exportFile = path;
    if (path.isEmpty()) {
        if (m_exportTimer) {
            m_exportTimer->stop();
        }
        return false;
    }
    if (!m_exportTimer) {
        m_exportTimer = new QTimer(this);
        m_exportTimer->setSingleShot(true);
        m_exportTimer->setInterval(ExportMilliseconds);
        connect(m_exportTimer, &QTimer::timeout, this, &Engine::writeExport);
        connect(this, &Engine::eventsChanged, this, [this] {
            if (!m_exportFile.isEmpty()) {
                m_exportTimer->start();
            }
        });
    }
    return writeExport();
}

bool Engine::writeExport()
{
    if (m_exportFile.isEmpty()) {
        return false;
    }
    const QByteArray wanted = exportedCalendar();
    QFile existing(m_exportFile);
    if (existing.open(QIODevice::ReadOnly) && existing.readAll() == wanted) {
        return true; // whoever reads the file is not made to read it again
    }
    existing.close();
    QDir().mkpath(QFileInfo(m_exportFile).absolutePath());
    // Beside it, and then in its place: nobody ever reads half a file.
    QSaveFile file(m_exportFile);
    if (!file.open(QIODevice::WriteOnly) || file.write(wanted) != wanted.size() || !file.commit()) {
        qWarning("The calendar file for other programs could not be written: %s", qPrintable(file.errorString()));
        return false;
    }
    return true;
}

// Synchronization

bool Engine::isSyncing() const
{
    return !m_syncing.isEmpty();
}

double Engine::syncProgress() const
{
    return m_syncTotal > 0 ? double(m_syncDone) / m_syncTotal : -1;
}

int Engine::pendingChanges() const
{
    int count = 0;
    for (const State &state : m_state) {
        for (const Item &item : state.items) {
            count += item.dirty != ItemRecord::Clean;
        }
    }
    return count;
}

void Engine::syncAll()
{
    const QList<Account> accounts = m_accounts;
    for (const Account &account : accounts) {
        syncAccount(account.id);
    }
}

void Engine::syncFinished(const QString &accountId)
{
    if (m_syncing.remove(accountId)) {
        if (m_syncing.isEmpty()) {
            m_syncTotal = 0;
            m_syncDone = 0;
            Q_EMIT syncProgressChanged();
        }
        Q_EMIT syncingChanged();
    }
}

void Engine::syncAccount(const QString &id)
{
    const Account *found = account(id);
    if (found && found->type == Account::System) {
        // No server to ask: the files are at hand. What could not be
        // written before is tried again first.
        const QList<Collection> collections = m_collections;
        for (const Collection &collection : collections) {
            if (collection.accountId == id) {
                push(collection.id);
            }
        }
        readSystemCalendars();
        return;
    }
    if (!found || found->type == Account::Local || m_syncing.contains(id) || !m_auth) {
        return;
    }
    m_syncing.insert(id, 0);
    Q_EMIT syncingChanged();
    m_auth(*found, [this, id](const QByteArray &authorization, const QString &error) {
        const Account *found = account(id);
        if (!found || !m_syncing.contains(id)) {
            return;
        }
        if (!error.isEmpty()) {
            setAccountError(id, error);
            syncFinished(id);
            return;
        }
        CalendarClient *client = clientFor(*found, authorization);
        client->listCalendars(found->url, [this, id, client](const DavReply &reply, const QList<CalendarInfo> &calendars) {
            if (!account(id) || !m_syncing.contains(id)) {
                return;
            }
            if (!reply.ok) {
                setAccountError(id, reply.error);
                syncFinished(id);
                return;
            }
            setAccountError(id, {});
            reconcile(id, calendars);

            QList<QPair<QString, QString>> todo; // calendar and what the server says its state is
            for (const CalendarInfo &info : calendars) {
                for (const Collection &collection : std::as_const(m_collections)) {
                    if (collection.accountId == id && collection.url == info.url) {
                        todo.append({collection.id, info.ctag});
                    }
                }
            }
            if (todo.isEmpty()) {
                syncFinished(id);
                return;
            }
            m_syncing[id] = todo.size();
            m_syncTotal += todo.size();
            Q_EMIT syncProgressChanged();
            const auto oneDone = [this, id] {
                if (m_syncing.contains(id)) {
                    ++m_syncDone;
                    Q_EMIT syncProgressChanged();
                }
                if (m_syncing.contains(id) && --m_syncing[id] <= 0) {
                    syncFinished(id);
                }
            };
            for (const auto &[collectionId, ctag] : std::as_const(todo)) {
                // What was changed here goes to the server first; then what changed there is fetched.
                push(collectionId, [=, this] {
                    const Collection *collection = this->collection(collectionId);
                    if (!collection || !m_clients.contains(id)) {
                        oneDone();
                        return;
                    }
                    State &state = m_state[collectionId];
                    const bool pushed = state.pushedSomething;
                    state.pushedSomething = false;
                    if (!pushed && !ctag.isEmpty() && ctag == collection->ctag) {
                        oneDone(); // nothing changed in this calendar
                        return;
                    }
                    // After sending, the state the server reported before is out of date.
                    pull(collectionId, client, pushed ? QString() : ctag, oneDone);
                });
            }
        });
    });
}

void Engine::pull(const QString &collectionId, CalendarClient *client, const QString &ctag, const std::function<void()> &done)
{
    const Collection *found = collection(collectionId);
    if (!found) {
        done();
        return;
    }
    const QUrl url = found->url;
    const QString accountId = found->accountId;
    client->listEtags(url, [=, this](const DavReply &reply, const QHash<QString, QString> &etags) {
        if (!m_state.contains(collectionId)) {
            done();
            return;
        }
        if (!reply.ok) {
            setAccountError(accountId, reply.error);
            done();
            return;
        }
        State &state = m_state[collectionId];
        QStringList wanted;
        for (auto it = etags.cbegin(); it != etags.cend(); ++it) {
            const auto item = state.items.constFind(it.key());
            if (item == state.items.cend() || (item->dirty == ItemRecord::Clean && item->etag != it.value())) {
                wanted.append(it.key());
            }
        }
        bool changed = false;
        const QStringList known = state.items.keys();
        m_db.begin();
        for (const QString &href : known) {
            if (!etags.contains(href) && state.items.value(href).dirty == ItemRecord::Clean) {
                dropItem(collectionId, href);
                changed = true;
            }
        }
        m_db.commit();
        const auto finish = [=, this](bool complete, bool changed) {
            Collection *found = findCollection(collectionId);
            if (found && complete && found->ctag != ctag) {
                found->ctag = ctag;
                m_db.saveCollection(*found);
            }
            if (changed) {
                Q_EMIT eventsChanged();
            }
            done();
        };
        if (wanted.isEmpty()) {
            finish(true, changed);
            return;
        }
        client->fetch(url, wanted, [=, this](const DavReply &reply, const QList<FetchedItem> &items) {
            if (!m_state.contains(collectionId)) {
                done();
                return;
            }
            if (!reply.ok) {
                setAccountError(accountId, reply.error);
                finish(false, changed);
                return;
            }
            const State &state = m_state[collectionId];
            m_db.begin();
            for (const FetchedItem &item : items) {
                if (state.items.value(item.href).dirty == ItemRecord::Clean) {
                    setItem(collectionId, item.href, item.etag, item.ics, ItemRecord::Clean);
                }
            }
            m_db.commit();
            finish(true, changed || !items.isEmpty());
        });
    });
}

void Engine::push(const QString &collectionId, const std::function<void()> &done)
{
    const Collection *found = collection(collectionId);
    const Account *owner = found ? account(found->accountId) : nullptr;
    if (!owner) {
        if (done) {
            done();
        }
        return;
    }
    State &state = m_state[collectionId];
    if (done) {
        state.afterPush.append(done);
    }
    if (state.pushing) {
        return;
    }
    state.failed.clear();
    QStringList pending;
    for (auto it = state.items.cbegin(); it != state.items.cend(); ++it) {
        if (it->dirty != ItemRecord::Clean && !state.held.contains(it.key())) {
            pending.append(it.key());
        }
    }
    if (owner->type == Account::Local) {
        // Nothing to send anywhere: what is stored is all there is.
        for (const QString &href : std::as_const(pending)) {
            const Item item = state.items.value(href);
            if (item.dirty == ItemRecord::Deleted) {
                dropItem(collectionId, href);
            } else {
                setItem(collectionId, href, item.etag, item.ics, ItemRecord::Clean);
            }
        }
        pushFinished(collectionId);
        return;
    }
    if (owner->type == Account::System) {
        // No server to send to: the file is at hand.
        if (!pending.isEmpty()) {
            writeSystemCalendar(collectionId, pending);
        }
        pushFinished(collectionId);
        return;
    }
    if (pending.isEmpty() || !m_auth) {
        pushFinished(collectionId);
        return;
    }
    state.pushing = true;
    const QString accountId = owner->id;
    m_auth(*owner, [=, this](const QByteArray &authorization, const QString &error) {
        const Account *owner = account(accountId);
        if (!owner || !m_state.contains(collectionId)) {
            return;
        }
        if (!error.isEmpty()) {
            setAccountError(accountId, error);
            pushFinished(collectionId);
            return;
        }
        pushNext(collectionId, clientFor(*owner, authorization));
    });
}

void Engine::pushFinished(const QString &collectionId)
{
    if (!m_state.contains(collectionId)) {
        return;
    }
    State &state = m_state[collectionId];
    state.pushing = false;
    // What the server did not take is said for as long as that is so.
    const QString unsent = state.failed.isEmpty() ? QString() : *state.failed.cbegin();
    if (state.unsent != unsent) {
        state.unsent = unsent;
        Q_EMIT errorsChanged();
    }
    const QList<std::function<void()>> callbacks = state.afterPush;
    state.afterPush.clear();
    for (const auto &callback : callbacks) {
        callback();
    }
}

void Engine::pushNext(const QString &collectionId, CalendarClient *client)
{
    const Collection *found = collection(collectionId);
    if (!found) {
        return;
    }
    State &state = m_state[collectionId];
    QString href;
    for (auto it = state.items.cbegin(); it != state.items.cend(); ++it) {
        if (it->dirty != ItemRecord::Clean && !state.held.contains(it.key()) && !state.failed.contains(it.key())) {
            href = it.key();
            break;
        }
    }
    if (href.isEmpty()) {
        pushFinished(collectionId);
        return;
    }
    const Item item = state.items.value(href);
    const QString accountId = found->accountId;
    const QString calendarName = found->name;

    // What to do when the server did not take it.
    const auto refused = [=, this](const DavReply &reply) {
        State &state = m_state[collectionId];
        if (reply.status == 412 || reply.status == 409) {
            Q_EMIT notice(i18nc("@info", "An event was changed elsewhere in the meantime. The newer version was kept."));
            resolveConflict(collectionId, href, client);
        } else if (reply.status == 403) {
            Q_EMIT notice(i18nc("@info", "The calendar “%1” cannot be changed, so the change was taken back.", calendarName));
            resolveConflict(collectionId, href, client);
        } else if (reply.status == 0 || reply.status == 401 || reply.status >= 500) {
            // The server cannot be used right now; everything stays for the next time.
            setAccountError(accountId, reply.error);
            pushFinished(collectionId);
        } else {
            // It would not be taken the next time either, so it is said which one it is.
            const Event::Ptr event = masterOf(item.events);
            const QString title = !event || event->summary().isEmpty() ? i18nc("@info shown in place of the title of an event that has none", "No Title")
                                                                        : event->summary();
            state.failed.insert(href,
                                i18nc("@info %1 is the title of an event, %2 says what went wrong", "The change to “%1” could not be sent. %2", title, reply.error));
            pushNext(collectionId, client);
        }
    };

    if (item.dirty == ItemRecord::Deleted) {
        client->remove(QUrl(href), item.etag, [=, this](const DavReply &reply) {
            if (!m_state.contains(collectionId)) {
                return;
            }
            if (reply.ok || reply.status == 404 || reply.status == 410) {
                m_state[collectionId].pushedSomething = true;
                dropItem(collectionId, href);
                pushNext(collectionId, client);
            } else {
                refused(reply);
            }
        });
        return;
    }
    client->put(QUrl(href), item.ics, item.etag, [=, this](const DavReply &reply) {
        if (!m_state.contains(collectionId)) {
            return;
        }
        if (!reply.ok) {
            refused(reply);
            return;
        }
        m_state[collectionId].pushedSomething = true;
        setAccountError(accountId, {});
        const auto stored = [=, this](const QString &etag) {
            if (!m_state.contains(collectionId) || !m_state[collectionId].items.contains(href)) {
                return;
            }
            const Item now = m_state[collectionId].items.value(href);
            // It may have been changed again while this was under way.
            const bool unchanged = now.dirty == ItemRecord::Changed && now.ics == item.ics;
            setItem(collectionId, href, etag, now.ics, unchanged ? int(ItemRecord::Clean) : now.dirty);
            pushNext(collectionId, client);
        };
        if (reply.etag.isEmpty()) {
            // Without the new version's mark, the next change would look like a conflict.
            client->etagOf(QUrl(href), [=](const DavReply &reply) {
                stored(reply.etag);
            });
        } else {
            stored(reply.etag);
        }
    });
}

void Engine::resolveConflict(const QString &collectionId, const QString &href, CalendarClient *client)
{
    const Collection *found = collection(collectionId);
    if (!found) {
        return;
    }
    client->fetch(found->url, {href}, [=, this](const DavReply &reply, const QList<FetchedItem> &items) {
        if (!m_state.contains(collectionId)) {
            return;
        }
        if (!reply.ok) {
            m_state[collectionId].failed.insert(href, reply.error);
        } else if (items.isEmpty()) {
            dropItem(collectionId, href); // deleted on the server
        } else {
            setItem(collectionId, href, items.first().etag, items.first().ics, ItemRecord::Clean);
        }
        Q_EMIT eventsChanged();
        pushNext(collectionId, client);
    });
}
