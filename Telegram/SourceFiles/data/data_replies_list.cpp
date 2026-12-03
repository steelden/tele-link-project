/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "data/data_replies_list.h"

#include "base/call_delayed.h"

#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_helpers.h"
#include "main/main_session.h"
#include "data/data_histories.h"
#include "data/data_session.h"
#include "data/data_changes.h"
#include "data/data_channel.h"
#include "data/data_messages.h"
#include "data/data_forum.h"
#include "data/data_forum_topic.h"
#include "window/notifications_manager.h"
#include "core/application.h"
#include "lang/lang_keys.h"
#include "apiwrap.h"
#include "main/main_account.h"
#include "mtslink/data_adapters.h"
#include "mtslink/session.h"
#include "data/data_groups.h"

namespace Data {
namespace {

// MTS Link: a message with several files is an album, the message with its
// extra files (a group). The album is drawn on the last item of the group,
// all the items are in the list, or the comment is not shown at all.
void PushMtsLinkItem(
		std::vector<MsgId> &list,
		not_null<HistoryItem*> item,
		MsgId rootId) {
	const auto peerId = item->history()->peer->id;
	const auto push = [&](MsgId id) {
		// The messages from the cache have no parent: their thread is
		// known by the list (a jump to a reply in the thread scrolls it).
		MtsLink::registerThreadRoot(peerId, id, rootId);
		if (!ranges::contains(list, id)) {
			list.push_back(id);
		}
	};
	push(item->id);
	if (const auto group = item->history()->owner().groups().find(item)) {
		for (const auto &other : group->items) {
			push(other->id);
		}
	}
}

// Whether the item is an extra file of an album already in the list.
[[nodiscard]] bool MtsLinkGroupInList(
		const std::vector<MsgId> &list,
		not_null<HistoryItem*> item) {
	if (const auto group = item->history()->owner().groups().find(item)) {
		for (const auto &other : group->items) {
			if (other != item && ranges::contains(list, other->id)) {
				return true;
			}
		}
	}
	return false;
}

constexpr auto kMessagesPerPage = 50;
constexpr auto kReadRequestTimeout = crl::time(100);
constexpr auto kMaxMessagesToDeleteMyTopic = 10;

[[nodiscard]] HistoryItem *GenerateDivider(
		not_null<History*> history,
		TimeId date,
		const QString &text) {
	return history->makeMessage({
		.id = history->nextNonHistoryEntryId(),
		.flags = MessageFlag::FakeHistoryItem,
		.date = date,
	}, PreparedServiceText{ { .text = text } });
}

[[nodiscard]] bool IsCreating(not_null<History*> history, MsgId rootId) {
	if (const auto forum = history->asForum()) {
		return forum->creating(rootId);
	}
	return false;
}

} // namespace

struct RepliesList::Viewer {
	MessagesSlice slice;
	MsgId around = 0;
	int limitBefore = 0;
	int limitAfter = 0;
	int injectedForRoot = 0;
	base::has_weak_ptr guard;
	bool scheduled = false;
};

RepliesList::RepliesList(
	not_null<History*> history,
	MsgId rootId,
	ForumTopic *owningTopic)
: _history(history)
, _owningTopic(owningTopic)
, _rootId(rootId)
, _creating(IsCreating(history, rootId))
, _readRequestTimer([=] { sendReadTillRequest(); }) {
	if (_owningTopic) {
		_owningTopic->destroyed(
		) | rpl::on_next([=] {
			_owningTopic = nullptr;
			subscribeToUpdates();
		}, _lifetime);
	} else {
		subscribeToUpdates();
	}
}

RepliesList::~RepliesList() {
	histories().cancelRequest(base::take(_beforeId));
	histories().cancelRequest(base::take(_afterId));
	if (_readRequestTimer.isActive()) {
		sendReadTillRequest();
	}
	if (_divider) {
		_divider->destroy();
	}
}

void RepliesList::subscribeToUpdates() {
	_history->owner().repliesReadTillUpdates(
	) | rpl::filter([=](const RepliesReadTillUpdate &update) {
		return (update.id.msg == _rootId)
			&& (update.id.peer == _history->peer->id);
	}) | rpl::on_next([=](const RepliesReadTillUpdate &update) {
		apply(update);
	}, _lifetime);

	_history->session().changes().messageUpdates(
		MessageUpdate::Flag::NewAdded
		| MessageUpdate::Flag::NewMaybeAdded
		| MessageUpdate::Flag::ReplyToTopAdded
		| MessageUpdate::Flag::Destroyed
	) | rpl::on_next([=](const MessageUpdate &update) {
		apply(update);
	}, _lifetime);

	_history->session().changes().topicUpdates(
		TopicUpdate::Flag::Creator
	) | rpl::on_next([=](const TopicUpdate &update) {
		apply(update);
	}, _lifetime);

	_history->owner().channelDifferenceTooLong(
	) | rpl::on_next([=](not_null<ChannelData*> channel) {
		if (channel == _history->peer) {
			applyDifferenceTooLong();
		}
	}, _lifetime);
}

void RepliesList::apply(const RepliesReadTillUpdate &update) {
	if (update.out) {
		setOutboxReadTill(update.readTillId);
	} else if (update.readTillId >= _inboxReadTillId) {
		setInboxReadTill(
			update.readTillId,
			computeUnreadCountLocally(update.readTillId));
	}
}

void RepliesList::apply(const MessageUpdate &update) {
	if (applyUpdate(update)) {
		_instantChanges.fire({});
	}
}

void RepliesList::apply(const TopicUpdate &update) {
	if (update.topic->history() == _history
		&& update.topic->rootId() == _rootId) {
		if (update.flags & TopicUpdate::Flag::Creator) {
			applyTopicCreator(update.topic->creatorId());
		}
	}
}

void RepliesList::applyTopicCreator(PeerId creatorId) {
	const auto owner = &_history->owner();
	const auto peerId = _history->peer->id;
	for (const auto &id : _list) {
		if (const auto item = owner->message(peerId, id)) {
			if (item->from()->id == creatorId) {
				owner->requestItemResize(item);
			}
		}
	}
}

rpl::producer<MessagesSlice> RepliesList::source(
		MessagePosition aroundId,
		int limitBefore,
		int limitAfter) {
	const auto around = aroundId.fullId.msg;
	return [=](auto consumer) {
		auto lifetime = rpl::lifetime();
		const auto viewer = lifetime.make_state<Viewer>();
		const auto push = [=] {
			if (viewer->scheduled) {
				viewer->scheduled = false;
				if (buildFromData(viewer)) {
					appendClientSideMessages(viewer->slice);
					consumer.put_next_copy(viewer->slice);
				}
			}
		};
		const auto pushInstant = [=] {
			viewer->scheduled = true;
			push();
		};
		const auto pushDelayed = [=] {
			if (!viewer->scheduled) {
				viewer->scheduled = true;
				crl::on_main(&viewer->guard, push);
			}
		};
		viewer->around = around;
		viewer->limitBefore = limitBefore;
		viewer->limitAfter = limitAfter;

		_history->session().changes().historyUpdates(
			_history,
			HistoryUpdate::Flag::ClientSideMessages
		) | rpl::on_next(pushDelayed, lifetime);

		_history->session().changes().messageUpdates(
			MessageUpdate::Flag::Destroyed
		) | rpl::filter([=](const MessageUpdate &update) {
			return applyItemDestroyed(viewer, update.item);
		}) | rpl::on_next(pushDelayed, lifetime);

		_listChanges.events(
		) | rpl::on_next(pushDelayed, lifetime);

		_instantChanges.events(
		) | rpl::on_next(pushInstant, lifetime);

		pushInstant();
		return lifetime;
	};
}

void RepliesList::appendClientSideMessages(MessagesSlice &slice) {
	const auto &messages = _history->clientSideMessages();
	if (messages.empty()) {
		return;
	} else if (slice.ids.empty()) {
		if (slice.skippedBefore != 0 || slice.skippedAfter != 0) {
			return;
		}
		slice.ids.reserve(messages.size());
		for (const auto &item : messages) {
			if (!item->inThread(_rootId)) {
				continue;
			}
			slice.ids.push_back(item->fullId());
		}
		ranges::sort(slice.ids);
		return;
	}
	const auto &owner = _history->owner();
	auto dates = std::vector<TimeId>();
	dates.reserve(slice.ids.size());
	for (const auto &id : slice.ids) {
		const auto message = owner.message(id);
		Assert(message != nullptr);

		dates.push_back(message->date());
	}
	for (const auto &item : messages) {
		if (!item->inThread(_rootId)) {
			continue;
		}
		const auto date = item->date();
		if (date < dates.front()) {
			if (slice.skippedBefore != 0) {
				if (slice.skippedBefore) {
					++*slice.skippedBefore;
				}
				continue;
			}
			dates.insert(dates.begin(), date);
			slice.ids.insert(slice.ids.begin(), item->fullId());
		} else {
			auto to = dates.size();
			for (; to != 0; --to) {
				const auto checkId = slice.ids[to - 1].msg;
				if (dates[to - 1] > date) {
					continue;
				} else if (dates[to - 1] < date
					|| IsServerMsgId(checkId)
					|| checkId < item->id) {
					break;
				}
			}
			dates.insert(dates.begin() + to, date);
			slice.ids.insert(slice.ids.begin() + to, item->fullId());
		}
	}
}

rpl::producer<int> RepliesList::fullCount() const {
	return _fullCount.value() | rpl::filter_optional();
}

rpl::producer<std::optional<int>> RepliesList::maybeFullCount() const {
	return _fullCount.value();
}

bool RepliesList::unreadCountKnown() const {
	return _unreadCount.current().has_value();
}

int RepliesList::unreadCountCurrent() const {
	return _unreadCount.current().value_or(0);
}

rpl::producer<std::optional<int>> RepliesList::unreadCountValue() const {
	return _unreadCount.value();
}

void RepliesList::injectRootMessageAndReverse(not_null<Viewer*> viewer) {
	injectRootMessage(viewer);
	ranges::reverse(viewer->slice.ids);
}

void RepliesList::injectRootMessage(not_null<Viewer*> viewer) {
	const auto slice = &viewer->slice;
	viewer->injectedForRoot = 0;
	if (slice->skippedBefore != 0) {
		return;
	}
	const auto root = lookupRoot();
	if (!root
		|| (_rootId == Data::ForumTopic::kGeneralId)
		|| (root->topicRootId() != Data::ForumTopic::kGeneralId)) {
		return;
	}
	injectRootDivider(root, slice);

	if (const auto group = _history->owner().groups().find(root)) {
		for (const auto &item : ranges::views::reverse(group->items)) {
			slice->ids.push_back(item->fullId());
		}
		viewer->injectedForRoot = group->items.size();
		if (slice->fullCount) {
			*slice->fullCount += group->items.size();
		}
	} else {
		slice->ids.push_back(root->fullId());
		viewer->injectedForRoot = 1;
	}
	if (slice->fullCount) {
		*slice->fullCount += viewer->injectedForRoot;
	}
}

void RepliesList::injectRootDivider(
		not_null<HistoryItem*> root,
		not_null<MessagesSlice*> slice) {
	const auto withComments = !slice->ids.empty();
	const auto text = [&] {
		return withComments
			? tr::lng_replies_discussion_started(tr::now)
			: tr::lng_replies_no_comments(tr::now);
	};
	if (!_divider) {
		_dividerWithComments = withComments;
		_divider = GenerateDivider(
			_history,
			root->date(),
			text());
	} else if (_dividerWithComments != withComments) {
		_dividerWithComments = withComments;
		_divider->updateServiceText(PreparedServiceText{ { text() } });
	}
	slice->ids.push_back(_divider->fullId());
}

bool RepliesList::buildFromData(not_null<Viewer*> viewer) {
	if (_creating
		|| (_list.empty() && _skippedBefore == 0 && _skippedAfter == 0)) {
		viewer->slice.ids.clear();
		viewer->slice.nearestToAround = FullMsgId();
		viewer->slice.fullCount
			= viewer->slice.skippedBefore
			= viewer->slice.skippedAfter
			= 0;
		viewer->injectedForRoot = 0;
		injectRootMessageAndReverse(viewer);
		return true;
	}
	const auto isMtsLink = MtsLink::hasChatId(_history->peer->id);
	const auto around = [&] {
		if (isMtsLink
			&& viewer->around == Data::MaxMessagePosition.fullId.msg) {
			// The end of the thread: reloaded from the end if only its
			// start is loaded (after a jump to the thread start).
			return MsgId(0);
		} else if (viewer->around != ShowAtUnreadMsgId) {
			return viewer->around;
		} else if (isMtsLink) {
			// The unread messages are at the end: if only the start of the
			// thread is loaded, it is reloaded from the end.
			return (_list.empty() || _skippedAfter != 0)
				? MsgId(0)
				: _list.front();
		} else if (lookupRoot()) {
			return computeInboxReadTillFull();
		} else if (_owningTopic) {
			return computeInboxReadTillFull();
		}
		return viewer->around;
	}();
	if (_list.empty()
		|| (!around && _skippedAfter != 0)
		|| (!isMtsLink && around > _list.front() && _skippedAfter != 0)
		|| (!isMtsLink && around > 0 && around < _list.back() && _skippedBefore != 0)) {
		loadAround(around);
		return false;
	}
	// MTS Link: a jump to an older message of the thread (a reply quote):
	// the older pages are loaded till it, then it is shown again.
	if (isMtsLink
		&& around
		&& around != _rootId
		&& around != Data::MinMessagePosition.fullId.msg
		&& around != Data::MaxMessagePosition.fullId.msg
		&& around != ShowAtUnreadMsgId
		&& !(_divider && around == _divider->id)
		&& !_mtsLinkSeekId
		&& _skippedBefore.value_or(0) != 0
		&& !ranges::contains(_list, around)
		&& MtsLink::threadRootFor(_history->peer->id, around) == _rootId) {
		_mtsLinkSeekId = around;
		_mtsLinkSeekPages = 0;
		loadBefore();
	}
	const auto i = [&] {
		if (!around) {
			return isMtsLink ? begin(_list) : end(_list);
		}
		if (isMtsLink) {
			const auto it = ranges::find(_list, around);
			if (it != end(_list)) {
				return it;
			}
			// MinMessagePosition (the list scrolled to the top) is the
			// oldest loaded message, not the newest one.
			const auto atTop = (around == _rootId)
				|| (around == Data::MinMessagePosition.fullId.msg)
				|| (_divider && around == _divider->id);
			return atTop ? end(_list) : begin(_list);
		}
		return ranges::lower_bound(_list, around, std::greater<>());
	}();
	const auto availableBefore = int(end(_list) - i);
	const auto availableAfter = int(i - begin(_list));
	const auto useBefore = std::min(availableBefore, viewer->limitBefore + 1);
	const auto useAfter = std::min(availableAfter, viewer->limitAfter);
	const auto slice = &viewer->slice;
	if (_skippedBefore.has_value()) {
		slice->skippedBefore
			= (*_skippedBefore + (availableBefore - useBefore));
	}
	if (_skippedAfter.has_value()) {
		slice->skippedAfter
			= (*_skippedAfter + (availableAfter - useAfter));
	}

	const auto peerId = _history->peer->id;
	slice->ids.clear();
	auto nearestToAround = std::optional<MsgId>();
	if (isMtsLink && around && i != end(_list) && *i == around) {
		nearestToAround = around;
	}
	slice->ids.reserve(useAfter + useBefore);
	for (auto j = i - useAfter, e = i + useBefore; j != e; ++j) {
		const auto id = *j;
		if (id == _rootId) {
			continue;
		} else if (!nearestToAround && id < around) {
			nearestToAround = (j == i - useAfter)
				? id
				: *(j - 1);
		}
		slice->ids.emplace_back(peerId, id);
	}
	slice->nearestToAround = FullMsgId(
		peerId,
		nearestToAround.value_or(
			slice->ids.empty() ? 0 : slice->ids.back().msg));
	slice->fullCount = _fullCount.current();

	injectRootMessageAndReverse(viewer);

	if (_skippedBefore != 0 && useBefore < viewer->limitBefore + 1) {
		loadBefore();
	}
	if (_skippedAfter != 0 && useAfter < viewer->limitAfter) {
		loadAfter();
	}

	return true;
}

bool RepliesList::applyItemDestroyed(
		not_null<Viewer*> viewer,
		not_null<HistoryItem*> item) {
	if (item->history() != _history || !item->isRegular()) {
		return false;
	}
	const auto fullId = item->fullId();
	for (auto i = 0; i != viewer->injectedForRoot; ++i) {
		if (viewer->slice.ids[i] == fullId) {
			return true;
		}
	}
	return false;
}

bool RepliesList::applyUpdate(const MessageUpdate &update) {
	using Flag = MessageUpdate::Flag;

	if (update.item->history() != _history || !update.item->isRegular()) {
		return false;
	}

	const auto id = update.item->id;
	const auto peerId = _history->peer->id;
	const auto groupInList = MtsLink::hasChatId(peerId)
		&& MtsLinkGroupInList(_list, update.item);
	// MTS Link: a replied message made from its copy is not in the list.
	const auto inThread = !MtsLink::isRepliedCopy(peerId, id)
		&& (update.item->inThread(_rootId)
			|| (MtsLink::hasChatId(peerId)
				&& MtsLink::threadRootFor(peerId, id) == _rootId)
			|| groupInList);
	const auto added = (update.flags & Flag::ReplyToTopAdded);
	const auto i = ranges::lower_bound(_list, id, std::greater<>());
	if (update.flags & Flag::Destroyed) {
		if (!added && inThread) {
			changeUnreadCountByPost(id, -1);
		}
		if (i == end(_list) || *i != id) {
			return false;
		}
		_list.erase(i);
		if (MtsLink::hasChatId(_history->peer->id)) {
			if (const auto known = _fullCount.current()) {
				if (*known > 0) {
					_fullCount = (*known - 1);
				}
			}
		} else if (_skippedBefore && _skippedAfter) {
			_fullCount = *_skippedBefore + _list.size() + *_skippedAfter;
		} else if (const auto known = _fullCount.current()) {
			if (*known > 0) {
				_fullCount = (*known - 1);
			}
		}
		return true;
	} else if (!inThread) {
		return false;
	}
	if (added && !groupInList) {
		changeUnreadCountByPost(id, 1);
	}
	if (_skippedAfter != 0) {
		return false;
	}
	if (ranges::find(_list, id) != end(_list)) {
		return false;
	}
	if (MtsLink::hasChatId(_history->peer->id)) {
		if (_loadingHistorical) {
			return false;
		}
		_list.insert(begin(_list), id);
		if (const auto group = _history->owner().groups().find(
				update.item)) {
			for (const auto &other : group->items) {
				if (!ranges::contains(_list, other->id)) {
					_list.insert(begin(_list), other->id);
				}
			}
		}
	} else {
		_list.insert(i, id);
	}
	if (MtsLink::hasChatId(_history->peer->id)) {
		// An extra file of an album is the same comment, not counted.
		if (groupInList) {
		} else if (const auto known = _fullCount.current()) {
			_fullCount = *known + 1;
		}
	} else if (_skippedBefore && _skippedAfter) {
		_fullCount = *_skippedBefore + _list.size() + *_skippedAfter;
	} else if (const auto known = _fullCount.current()) {
		_fullCount = *known + 1;
	}
	return true;
}

void RepliesList::applyDifferenceTooLong() {
	if (!_creating && _skippedAfter.has_value()) {
		_skippedAfter = std::nullopt;
		_listChanges.fire({});
	}
}

void RepliesList::changeUnreadCountByPost(MsgId id, int delta) {
	if (!_inboxReadTillId) {
		setUnreadCount(std::nullopt);
		return;
	}
	const auto count = _unreadCount.current();
	if (count.has_value() && (id > _inboxReadTillId)) {
		setUnreadCount(std::max(*count + delta, 0));
	}
}

Histories &RepliesList::histories() {
	return _history->owner().histories();
}

HistoryItem *RepliesList::lookupRoot() {
	return _history->owner().message(_history->peer->id, _rootId);
}

void RepliesList::loadAround(MsgId id) {
	Expects(!_creating);

	if (_loadingAround && *_loadingAround == id) {
		return;
	}

	const auto peerId = _history->peer->id;
	if (MtsLink::hasChatId(peerId)) {
		LOG(("MtsLink Thread: %1 loaded from the server around %2, %3 in "
			"memory"
			).arg(_rootId.bare
			).arg(id.bare
			).arg(_list.size()));
		_loadingAround = id;
		const auto chatId = MtsLink::peerIdToChatId(peerId);
		const auto parentId = MtsLink::msgIdToMtsLinkId(peerId, _rootId);
		const auto session = &_history->session();
		auto *mts = session->account().mtsLinkSession();
		if (!mts) return;
		auto *msgs = mts->messages();
		const auto weak = base::make_weak(this);
		const auto done = [=](
				QList<MtsLink::Api::MessageData> messages,
				QList<MtsLink::Api::MemberProfile> profiles,
				QString rawLastId,
				int rawCount) {
			if (!weak || _loadingAround != id) {
				// Unloaded, or another request is loading (a refresh).
				return;
			}
			_loadingAround = std::nullopt;
			LOG(("MtsLink Thread: %1 page around %2: %3 messages, %4 raw"
				).arg(_rootId.bare
				).arg(id.bare
				).arg(messages.size()
				).arg(rawCount));
			if (rawCount < 0) {
				// Not an empty thread: the shown messages stay.
				_listChanges.fire({});
				return;
			}
			_mtsLinkServerLoaded = true;
			if (!id) {
				MtsLink::saveThreadToCache(
					session,
					chatId,
					parentId,
					messages,
					profiles);
			}
			mtsLinkApplyAround(id, messages, profiles, rawLastId, rawCount);
		};
		if (!id && _list.empty() && !_mtsLinkCacheTried) {
			// Shown from the cache at once, replaced by the server answer.
			_mtsLinkCacheTried = true;
			MtsLink::loadThreadFromCache(session, chatId, parentId, [=,
					weak = base::make_weak(this)](
					QList<MtsLink::Api::MessageData> messages,
					QList<MtsLink::Api::MemberProfile> profiles) {
				if (!weak || _mtsLinkServerLoaded || !_list.empty()) {
					return;
				}
				LOG(("MtsLink Thread: %1 shown from the cache, %2 messages"
					).arg(_rootId.bare
					).arg(messages.size()));
				const auto loading = _loadingAround;
				mtsLinkApplyAround(
					0,
					messages,
					profiles,
					QString(),
					int(messages.size()));
				_loadingAround = loading;
			});
		}
		msgs->loadThread(chatId, parentId, {}, false, 50, done);
		return;
	}

	histories().cancelRequest(base::take(_beforeId));
	histories().cancelRequest(base::take(_afterId));

	const auto send = [=](Fn<void()> finish) {
		return _history->session().api().request(MTPmessages_GetReplies(
			_history->peer->input(),
			MTP_int(_rootId),
			MTP_int(id), // offset_id
			MTP_int(0), // offset_date
			MTP_int(id ? (-kMessagesPerPage / 2) : 0), // add_offset
			MTP_int(kMessagesPerPage), // limit
			MTP_int(0), // max_id
			MTP_int(0), // min_id
			MTP_long(0) // hash
		)).done([=](const MTPmessages_Messages &result) {
			_beforeId = 0;
			_loadingAround = std::nullopt;
			finish();

			if (!id) {
				_skippedAfter = 0;
			} else {
				_skippedAfter = std::nullopt;
			}
			_skippedBefore = std::nullopt;
			_list.clear();
			if (processMessagesIsEmpty(result)) {
				_fullCount = _skippedBefore = _skippedAfter = 0;
			} else if (id) {
				Assert(!_list.empty());
				if (_list.front() <= id) {
					_skippedAfter = 0;
				} else if (_list.back() >= id) {
					_skippedBefore = 0;
				}
			}
			checkReadTillEnd();
		}).fail([=] {
			_beforeId = 0;
			_loadingAround = std::nullopt;
			finish();
		}).send();
	};
	_loadingAround = id;
	_beforeId = histories().sendRequest(
		_history,
		Histories::RequestType::History,
		send);
}

void RepliesList::mtsLinkApplyAround(
		MsgId id,
		const QList<MtsLink::Api::MessageData> &messages,
		const QList<MtsLink::Api::MemberProfile> &profiles,
		const QString &rawLastId,
		int rawCount) {
	const auto session = &_history->session();
	const auto peerId = _history->peer->id;
	if (!_mtsLinkInboxReadDate) {
		_mtsLinkInboxReadDate = _history->mtsLinkInboxReadDate();
	}

	for (const auto &p : profiles) {
		MtsLink::applyUserData(session, p);
	}

	if (!id) {
		_skippedAfter = 0;
	} else {
		_skippedAfter = std::nullopt;
	}
	_skippedBefore = std::nullopt;
	_list.clear();

	// The call materials are local, not in the server answer: a call
	// without a chat has only them in its thread.
	const auto locals = MtsLink::callMaterialMessages(
		peerId,
		_rootId);
	if (messages.isEmpty() && locals.empty()) {
		_fullCount = _skippedBefore = _skippedAfter = 0;
	} else {
		_loadingHistorical = true;
		for (int i = messages.size() - 1; i >= 0; --i) {
			const auto item = MtsLink::addMessage(
				session, messages[i], true);
			if (item) {
				PushMtsLinkItem(_list, item, _rootId);
			} else {
				// Temporary: a reply counted, not shown.
				LOG(("MtsLink Thread: %1 message %2 (type %3, parent '%4') "
					"not added"
					).arg(_rootId.bare
					).arg(messages[i].id
					).arg(int(messages[i].type)
					).arg(messages[i].parentId));
			}
		}
		_loadingHistorical = false;
		// Temporary: a reply counted, not shown.
		LOG(("MtsLink Thread: %1 applied %2 messages, %3 in the list, "
			"replies %4"
			).arg(_rootId.bare
			).arg(messages.size()
			).arg(_list.size()
			).arg([&] {
				const auto root = _history->owner().message(
					_history->peer->id,
					_rootId);
				return root ? root->repliesCount() : -1;
			}()));
		for (const auto &local : locals) {
			if (!ranges::contains(_list, local)) {
				_list.push_back(local);
			}
		}
		auto &owner = _history->owner();
		for (const auto &msgId : _list) {
			if (const auto item = owner.message(peerId, msgId)) {
				if (item->replyToTop() != _rootId) {
					item->ensureReplyComponent();
					item->setReplyFields(
						item->replyToTop() ? item->replyToTop() : _rootId,
						_rootId,
						false);
				}
				item->updateDependencyItem();
			}
		}
		ranges::sort(_list, [&](MsgId a, MsgId b) {
			const auto ia = owner.message(peerId, a);
			const auto ib = owner.message(peerId, b);
			if (!ia || !ib) return a > b;
			if (ia->date() != ib->date()) {
				return ia->date() > ib->date();
			}
			return a > b;
		});
		// The deleted messages are not in the list: by the server page.
		_skippedBefore = (rawCount >= 50) ? 1 : 0;
		_mtsLinkOlderFrom = rawLastId;
		_skippedAfter = 0;
		if (const auto root = _history->owner().message(peerId, _rootId)) {
			const auto apiCount = root->repliesCount();
			if (apiCount > 0) {
				_fullCount = apiCount;
			} else if (_skippedBefore == 0) {
				_fullCount = int(_list.size());
			}
		} else {
			if (_skippedBefore == 0) {
				_fullCount = int(_list.size());
			}
		}
	}
	applyMtsLinkRootUnread();
	checkReadTillEnd();
	if (id
		&& id != _rootId
		&& !ranges::contains(_list, id)
		&& _skippedBefore.value_or(0) != 0) {
		LOG(("MtsLink Thread: target %1 is older, loading pages"
			).arg(id.bare));
		_mtsLinkSeekId = id;
		_mtsLinkSeekPages = 0;
	}
	_listChanges.fire({});
	if (_mtsLinkSeekId && !_list.empty()) {
		loadBefore();
	}
}

void RepliesList::loadBefore() {
	Expects(!_list.empty());

	if (MtsLink::hasChatId(_history->peer->id)) {
		if (_loadingAround) {
			return;
		}
		const auto peerId = _history->peer->id;
		const auto lastMsgId = _list.back();
		// The oldest loaded on the server (the local call materials are
		// not there, the deleted ones are not in the list).
		const auto fromId = [&] {
			if (!_mtsLinkOlderFrom.isEmpty()) {
				return _mtsLinkOlderFrom;
			}
			for (auto i = _list.rbegin(); i != _list.rend(); ++i) {
				const auto id = MtsLink::msgIdToMtsLinkId(peerId, *i);
				if (!id.isEmpty()) {
					return id;
				}
			}
			return QString();
		}();
		if (fromId.isEmpty()) {
			_skippedBefore = 0;
			_listChanges.fire({});
			return;
		}
		const auto chatId = MtsLink::peerIdToChatId(peerId);
		const auto parentId = MtsLink::msgIdToMtsLinkId(peerId, _rootId);
		const auto session = &_history->session();
		auto *mts = session->account().mtsLinkSession();
		if (!mts) return;
		auto *msgs = mts->messages();
		_loadingAround = lastMsgId;
		const auto weak = base::make_weak(this);
		const auto done = [=](
				QList<MtsLink::Api::MessageData> messages,
				QList<MtsLink::Api::MemberProfile> profiles,
				QString rawLastId,
				int rawCount) {
			if (!weak || _loadingAround != lastMsgId) {
				// Unloaded, or another request is loading (a refresh).
				return;
			}
			_loadingAround = std::nullopt;
			LOG(("MtsLink Thread: %1 older page: %2 messages, %3 raw"
				).arg(_rootId.bare
				).arg(messages.size()
				).arg(rawCount));
			if (rawCount < 0) {
				// Not the thread start: repeated by the scroll.
				_listChanges.fire({});
				return;
			}

			if (_list.empty() || _list.back() != lastMsgId) {
				_listChanges.fire({});
				return;
			}

			for (const auto &p : profiles) {
				MtsLink::applyUserData(session, p);
			}

			_mtsLinkOlderFrom = rawLastId;
			if (messages.isEmpty()) {
				// Only the deleted ones in a full page: the next one.
				_skippedBefore = (rawCount >= 50) ? 1 : 0;
			} else {
				_loadingHistorical = true;
				for (int i = messages.size() - 1; i >= 0; --i) {
					const auto item = MtsLink::addMessage(
						session, messages[i], true);
					if (item) {
						PushMtsLinkItem(_list, item, _rootId);
					}
				}
				auto &owner = _history->owner();
				for (const auto &msgId : _list) {
					if (const auto item = owner.message(peerId, msgId)) {
						if (item->replyToTop() != _rootId) {
							item->ensureReplyComponent();
							item->setReplyFields(
								item->replyToTop() ? item->replyToTop() : _rootId,
								_rootId,
								false);
						}
						item->updateDependencyItem();
					}
				}
				ranges::sort(_list, [&](MsgId a, MsgId b) {
					const auto ia = owner.message(peerId, a);
					const auto ib = owner.message(peerId, b);
					if (!ia || !ib) return a > b;
					if (ia->date() != ib->date()) {
						return ia->date() > ib->date();
					}
					return a > b;
				});
				_loadingHistorical = false;
				_skippedBefore = (rawCount >= 50) ? 1 : 0;
			}
			if (_skippedBefore == 0 && _skippedAfter == 0) {
				const auto root = _history->owner().message(peerId, _rootId);
				const auto apiCount = root ? root->repliesCount() : 0;
				_fullCount = (apiCount > 0) ? apiCount : int(_list.size());
			}
			checkReadTillEnd();
			_listChanges.fire({});
			if (const auto seek = _mtsLinkSeekId) {
				constexpr auto kMaxSeekPages = 40;
				if (seek == _rootId && _skippedBefore == 0) {
					// Loaded till the thread start.
					LOG(("MtsLink Thread: %1 loaded to the top after %2 pages"
						).arg(seek.bare).arg(_mtsLinkSeekPages + 1));
					_mtsLinkSeekId = 0;
					if (const auto done = base::take(_mtsLinkTopLoaded)) {
						done();
					}
				} else if (ranges::contains(_list, seek)) {
					LOG(("MtsLink Thread: target %1 found after %2 pages"
						).arg(seek.bare).arg(_mtsLinkSeekPages + 1));
					_mtsLinkSeekId = 0;
					_mtsLinkSeekFound.fire_copy(seek);
				} else if (_skippedBefore.value_or(0) != 0
					&& ++_mtsLinkSeekPages < kMaxSeekPages) {
					loadBefore();
				} else {
					LOG(("MtsLink Thread: target %1 not found").arg(seek.bare));
					_mtsLinkSeekId = 0;
				}
			} else if (messages.isEmpty() && _skippedBefore.value_or(0)) {
				loadBefore();
			}
		};
		msgs->loadThread(chatId, parentId, fromId, false, 50, done);
		return;
	}

	if (_loadingAround) {
		histories().cancelRequest(base::take(_beforeId));
	} else if (_beforeId) {
		return;
	}

	const auto last = _list.back();
	const auto send = [=](Fn<void()> finish) {
		return _history->session().api().request(MTPmessages_GetReplies(
			_history->peer->input(),
			MTP_int(_rootId),
			MTP_int(last), // offset_id
			MTP_int(0), // offset_date
			MTP_int(0), // add_offset
			MTP_int(kMessagesPerPage), // limit
			MTP_int(0), // min_id
			MTP_int(0), // max_id
			MTP_long(0) // hash
		)).done([=](const MTPmessages_Messages &result) {
			_beforeId = 0;
			finish();

			if (_list.empty()) {
				return;
			} else if (_list.back() != last) {
				loadBefore();
			} else if (processMessagesIsEmpty(result)) {
				_skippedBefore = 0;
				if (_skippedAfter == 0) {
					_fullCount = _list.size();
				}
			}
		}).fail([=] {
			_beforeId = 0;
			finish();
		}).send();
	};
	_beforeId = histories().sendRequest(
		_history,
		Histories::RequestType::History,
		send);
}

void RepliesList::loadAfter() {
	Expects(!_list.empty());

	if (MtsLink::hasChatId(_history->peer->id)) {
		// After a jump to the thread start: the newer pages.
		if (_mtsLinkLoadingAfter || _skippedAfter == 0) {
			return;
		}
		const auto peerId = _history->peer->id;
		const auto chatId = MtsLink::peerIdToChatId(peerId);
		const auto parentId = MtsLink::msgIdToMtsLinkId(peerId, _rootId);
		const auto fromId = MtsLink::msgIdToMtsLinkId(peerId, _list.front());
		const auto mts = _history->session().account().mtsLinkSession();
		if (!mts || chatId.isEmpty() || fromId.isEmpty()) {
			return;
		}
		constexpr auto kPage = 50;
		_mtsLinkLoadingAfter = true;
		const auto weak = base::make_weak(this);
		mts->messages()->loadThread(chatId, parentId, fromId, true, kPage, [=](
				QList<MtsLink::Api::MessageData> messages,
				QList<MtsLink::Api::MemberProfile> profiles,
				QString,
				int rawCount) {
			const auto strong = weak.get();
			if (!strong) {
				return;
			}
			_mtsLinkLoadingAfter = false;
			if (rawCount < 0) {
				// Not the thread end: repeated by the scroll.
				return;
			}
			LOG(("MtsLink Thread: %1 newer page: %2 messages"
				).arg(_rootId.bare
				).arg(messages.size()));
			mtsLinkApplyPage(messages, profiles);
			_skippedAfter = (rawCount >= kPage) ? 1 : 0;
			_listChanges.fire({});
		});
		return;
	}

	if (_afterId) {
		return;
	}

	const auto first = _list.front();
	const auto send = [=](Fn<void()> finish) {
		return _history->session().api().request(MTPmessages_GetReplies(
			_history->peer->input(),
			MTP_int(_rootId),
			MTP_int(first + 1), // offset_id
			MTP_int(0), // offset_date
			MTP_int(-kMessagesPerPage), // add_offset
			MTP_int(kMessagesPerPage), // limit
			MTP_int(0), // min_id
			MTP_int(0), // max_id
			MTP_long(0) // hash
		)).done([=](const MTPmessages_Messages &result) {
			_afterId = 0;
			finish();

			if (_list.empty()) {
				return;
			} else if (_list.front() != first) {
				loadAfter();
			} else if (processMessagesIsEmpty(result)) {
				_skippedAfter = 0;
				if (_skippedBefore == 0) {
					_fullCount = _list.size();
				}
				checkReadTillEnd();
			}
		}).fail([=] {
			_afterId = 0;
			finish();
		}).send();
	};
	_afterId = histories().sendRequest(
		_history,
		Histories::RequestType::History,
		send);
}

bool RepliesList::processMessagesIsEmpty(const MTPmessages_Messages &result) {
	const auto guard = gsl::finally([&] { _listChanges.fire({}); });

	auto &owner = _history->owner();
	const auto list = result.match([&](
			const MTPDmessages_messagesNotModified &) {
		LOG(("API Error: received messages.messagesNotModified! "
			"(HistoryWidget::messagesReceived)"));
		return QVector<MTPMessage>();
	}, [&](const auto &data) {
		owner.processUsers(data.vusers());
		owner.processChats(data.vchats());
		return data.vmessages().v;
	});

	const auto fullCount = result.match([&](
			const MTPDmessages_messagesNotModified &) {
		LOG(("API Error: received messages.messagesNotModified! "
			"(HistoryWidget::messagesReceived)"));
		return 0;
	}, [&](const MTPDmessages_messages &data) {
		_history->peer->processTopics(data.vtopics());
		return int(data.vmessages().v.size());
	}, [&](const MTPDmessages_messagesSlice &data) {
		_history->peer->processTopics(data.vtopics());
		return data.vcount().v;
	}, [&](const MTPDmessages_channelMessages &data) {
		if (const auto channel = _history->peer->asChannel()) {
			channel->ptsReceived(data.vpts().v);
		} else {
			LOG(("API Error: received messages.channelMessages when "
				"no channel was passed! (HistoryWidget::messagesReceived)"));
		}
		_history->peer->processTopics(data.vtopics());
		return data.vcount().v;
	});

	if (list.isEmpty()) {
		return true;
	}

	const auto maxId = IdFromMessage(list.front());
	const auto wasSize = int(_list.size());
	const auto toFront = (wasSize > 0) && (maxId > _list.front());
	const auto localFlags = MessageFlags();
	const auto type = NewMessageType::Existing;
	auto refreshed = std::vector<MsgId>();
	if (toFront) {
		refreshed.reserve(_list.size() + list.size());
	}
	auto skipped = 0;
	for (const auto &message : list) {
		if (const auto item = owner.addNewMessage(message, localFlags, type)) {
			if (item->inThread(_rootId)) {
				if (toFront && item->id > _list.front()) {
					refreshed.push_back(item->id);
				} else if (_list.empty() || item->id < _list.back()) {
					_list.push_back(item->id);
				}
			} else {
				++skipped;
			}
		} else {
			++skipped;
		}
	}
	if (toFront) {
		refreshed.insert(refreshed.end(), _list.begin(), _list.end());
		_list = std::move(refreshed);
	}

	const auto nowSize = int(_list.size());
	auto &decrementFrom = toFront ? _skippedAfter : _skippedBefore;
	if (decrementFrom.has_value()) {
		*decrementFrom = std::max(
			*decrementFrom - (nowSize - wasSize),
			0);
	}

	const auto checkedCount = std::max(fullCount - skipped, nowSize);
	if (_skippedBefore && _skippedAfter) {
		auto &correct = toFront ? _skippedBefore : _skippedAfter;
		*correct = std::max(
			checkedCount - *decrementFrom - nowSize,
			0);
		*decrementFrom = checkedCount - *correct - nowSize;
		Assert(*decrementFrom >= 0);
	} else if (_skippedBefore) {
		*_skippedBefore = std::min(*_skippedBefore, checkedCount - nowSize);
		_skippedAfter = checkedCount - *_skippedBefore - nowSize;
	} else if (_skippedAfter) {
		*_skippedAfter = std::min(*_skippedAfter, checkedCount - nowSize);
		_skippedBefore = checkedCount - *_skippedAfter - nowSize;
	}
	_fullCount = checkedCount;

	checkReadTillEnd();

	if (const auto item = lookupRoot()) {
		if (const auto original = item->lookupDiscussionPostOriginal()) {
			if (_skippedAfter == 0 && !_list.empty()) {
				original->setCommentsMaxId(_list.front());
			} else {
				original->setCommentsPossibleMaxId(maxId);
			}
		}
	}

	Ensures(list.size() >= skipped);
	return (list.size() == skipped);
}

void RepliesList::setInboxReadTill(
		MsgId readTillId,
		std::optional<int> unreadCount) {
	const auto newReadTillId = std::max(readTillId.bare, int64(1));
	const auto isMtsLink = MtsLink::hasChatId(_history->peer->id);
	const auto ignore = !isMtsLink && (newReadTillId < _inboxReadTillId);
	if (ignore) {
		return;
	}
	const auto changed = isMtsLink
		? (newReadTillId != _inboxReadTillId)
		: (newReadTillId > _inboxReadTillId);
	if (changed) {
		_inboxReadTillId = newReadTillId;
		if (isMtsLink) {
			if (const auto item = _history->owner().message(
					_history->peer->id, MsgId(newReadTillId))) {
				if (item->date() > _mtsLinkInboxReadDate) {
					_mtsLinkInboxReadDate = item->date();
				}
			}
		}
	}
	if (!isMtsLink
		&& _skippedAfter == 0
		&& !_list.empty()
		&& _inboxReadTillId >= _list.front()) {
		unreadCount = 0;
	}
	const auto wasUnreadCount = _unreadCount;
	if (_unreadCount.current() != unreadCount
		&& (changed || unreadCount.has_value())) {
		setUnreadCount(unreadCount);
	}
}

MsgId RepliesList::inboxReadTillId() const {
	return _inboxReadTillId;
}

MsgId RepliesList::computeInboxReadTillFull() const {
	const auto local = _inboxReadTillId;
	if (MtsLink::hasChatId(_history->peer->id)) {
		return local;
	}
	if (const auto megagroup = _history->peer->asMegagroup()) {
		if (!megagroup->isForum() && megagroup->amIn()) {
			return std::max(local, _history->inboxReadTillId());
		}
	}
	return local;
}

void RepliesList::setOutboxReadTill(MsgId readTillId) {
	const auto newReadTillId = std::max(readTillId.bare, int64(1));
	if (newReadTillId > _outboxReadTillId) {
		_outboxReadTillId = newReadTillId;
		_history->session().changes().historyUpdated(
			_history,
			HistoryUpdate::Flag::OutboxRead);
	}
}

MsgId RepliesList::computeOutboxReadTillFull() const {
	const auto local = _outboxReadTillId;
	if (const auto megagroup = _history->peer->asMegagroup()) {
		if (!megagroup->isForum() && megagroup->amIn()) {
			return std::max(local, _history->outboxReadTillId());
		}
	}
	return local;
}

void RepliesList::setUnreadCount(std::optional<int> count) {
	_unreadCount = count;
	if (!count && !_readRequestTimer.isActive() && !_readRequestId) {
		reloadUnreadCountIfNeeded();
	}
}

int RepliesList::displayedUnreadCount() const {
	return (_inboxReadTillId > 1) ? unreadCountCurrent() : 0;
}

void RepliesList::mtsLinkApplyPage(
		const QList<MtsLink::Api::MessageData> &messages,
		const QList<MtsLink::Api::MemberProfile> &profiles) {
	const auto session = &_history->session();
	const auto peerId = _history->peer->id;
	for (const auto &p : profiles) {
		MtsLink::applyUserData(session, p);
	}
	_loadingHistorical = true;
	for (const auto &message : messages) {
		const auto item = MtsLink::addMessage(session, message, true);
		if (item) {
			PushMtsLinkItem(_list, item, _rootId);
		}
	}
	_loadingHistorical = false;
	auto &owner = _history->owner();
	for (const auto &msgId : _list) {
		if (const auto item = owner.message(peerId, msgId)) {
			if (item->replyToTop() != _rootId) {
				item->ensureReplyComponent();
				item->setReplyFields(
					item->replyToTop() ? item->replyToTop() : _rootId,
					_rootId,
					false);
			}
			item->updateDependencyItem();
		}
	}
	ranges::sort(_list, [&](MsgId a, MsgId b) {
		const auto ia = owner.message(peerId, a);
		const auto ib = owner.message(peerId, b);
		if (!ia || !ib) return a > b;
		if (ia->date() != ib->date()) {
			return ia->date() > ib->date();
		}
		return a > b;
	});
}

void RepliesList::mtsLinkRefresh() {
	_loadingAround = std::nullopt;
	loadAround(0);
}

void RepliesList::mtsLinkLoadFromStart(Fn<void()> done) {
	if (_skippedBefore == 0) {
		if (done) {
			done();
		}
		return;
	}
	const auto peerId = _history->peer->id;
	const auto chatId = MtsLink::peerIdToChatId(peerId);
	const auto parentId = MtsLink::msgIdToMtsLinkId(peerId, _rootId);
	const auto mts = _history->session().account().mtsLinkSession();
	if (!mts || chatId.isEmpty() || parentId.isEmpty()) {
		return;
	}
	constexpr auto kPage = 50;
	const auto weak = base::make_weak(this);
	LOG(("MtsLink Thread: loading %1 from the start").arg(_rootId.bare));
	mts->messages()->loadThread(chatId, parentId, parentId, true, kPage, [=](
			QList<MtsLink::Api::MessageData> messages,
			QList<MtsLink::Api::MemberProfile> profiles,
			QString,
			int rawCount) {
		const auto strong = weak.get();
		if (!strong) {
			return;
		}
		LOG(("MtsLink Thread: %1 start page: %2 messages"
			).arg(_rootId.bare
			).arg(messages.size()));
		if (messages.isEmpty()) {
			// The "After" page is not given: page by page from the end.
			mtsLinkLoadToTop(done);
			return;
		}
		_list.clear();
		mtsLinkApplyPage(messages, profiles);
		_skippedBefore = 0;
		_skippedAfter = (rawCount >= kPage) ? 1 : 0;
		if (_skippedAfter == 0) {
			_fullCount = int(_list.size());
		}
		_listChanges.fire({});
		if (done) {
			done();
		}
	});
}

void RepliesList::mtsLinkLoadToTop(Fn<void()> done) {
	if (_list.empty() || _skippedBefore == 0) {
		if (done) {
			done();
		}
		return;
	}
	LOG(("MtsLink Thread: loading %1 to the top").arg(_rootId.bare));
	_mtsLinkTopLoaded = std::move(done);
	_mtsLinkSeekId = _rootId;
	_mtsLinkSeekPages = 0;
	loadBefore();
}

void RepliesList::applyMtsLinkRootUnread() {
	if (_list.empty()) {
		return;
	}
	const auto peerId = _history->peer->id;
	auto &data = _history->owner();
	const auto root = data.message(peerId, _rootId);
	const auto views = root ? root->Get<HistoryMessageViews>() : nullptr;
	// The server thread counter (the "Threads" folder row) is the exact
	// one, the root message may be not loaded or its counter not updated.
	const auto rootUnread = views
		? int(views->commentsMaxId.bare - views->commentsInboxReadTillId.bare)
		: -1;
	const auto entryUnread = MtsLink::threadEntryUnreadCount(peerId, _rootId);
	if (rootUnread < 0 && entryUnread < 0) {
		return;
	}
	const auto unread = std::max(rootUnread, entryUnread);
	// The list is newest first: the read till message is right after the
	// unread ones (the ids are hashes, only the dates are ordered).
	if (unread <= 0) {
		if (const auto newest = data.message(peerId, _list.front())) {
			_mtsLinkInboxReadDate = newest->date();
			_inboxReadTillId = newest->id;
		}
		_unreadCount = 0;
	} else if (unread < int(_list.size())) {
		if (const auto lastRead = data.message(peerId, _list[unread])) {
			_mtsLinkInboxReadDate = lastRead->date();
			_inboxReadTillId = lastRead->id;
		}
		_unreadCount = unread;
	} else {
		// All the loaded messages are unread: the read date is before them
		// (it was the read date of the chat itself, newer than the replies,
		// and the reads of the thread were skipped as older).
		const auto oldest = data.message(peerId, _list.back());
		_mtsLinkInboxReadDate = oldest ? (oldest->date() - 1) : TimeId(0);
		if (_skippedBefore == 0) {
			_inboxReadTillId = MsgId(1);
			_unreadCount = unread;
		}
	}
}

void RepliesList::setMtsLinkInboxReadDate(TimeId date) {
	if (date > _mtsLinkInboxReadDate) {
		_mtsLinkInboxReadDate = date;
	}
}

bool RepliesList::isServerSideUnread(
		not_null<const HistoryItem*> item) const {
	const auto till = item->out()
		? computeOutboxReadTillFull()
		: computeInboxReadTillFull();
	if (MtsLink::hasChatId(_history->peer->id)) {
		if (item->out()) {
			return MtsLink::isOutboxUnread(_history->peer->id, item->id);
		}
		if (!_mtsLinkInboxReadDate) {
			return true;
		}
		return item->date() > _mtsLinkInboxReadDate;
	}
	return (item->id > till);
}

void RepliesList::checkReadTillEnd() {
	if (_unreadCount.current() != 0
		&& _skippedAfter == 0
		&& !_list.empty()) {
		const auto isMtsLink = MtsLink::hasChatId(_history->peer->id);
		if (isMtsLink) {
			if (_mtsLinkInboxReadDate) {
				const auto frontItem = _history->owner().message(
					_history->peer->id, _list.front());
				if (frontItem
					&& _mtsLinkInboxReadDate >= frontItem->date()) {
					setUnreadCount(0);
				}
			}
		} else if (_inboxReadTillId >= _list.front()) {
			setUnreadCount(0);
		}
	}
}

std::optional<int> RepliesList::computeUnreadCountLocally(
		MsgId afterId) const {
	if (MtsLink::hasChatId(_history->peer->id)) {
		return std::nullopt;
	}
	Expects(afterId >= _inboxReadTillId);

	const auto currentUnreadCountAfter = _unreadCount.current();
	const auto startingMarkingAsRead = (currentUnreadCountAfter == 0)
		&& (_inboxReadTillId == 1)
		&& (afterId > 1);
	const auto wasUnreadCountAfter = startingMarkingAsRead
		? _fullCount.current().value_or(0)
		: currentUnreadCountAfter;
	const auto readTillId = std::max(afterId, _rootId);
	const auto wasReadTillId = _inboxReadTillId;
	const auto backLoaded = (_skippedBefore == 0);
	const auto frontLoaded = (_skippedAfter == 0);
	const auto fullLoaded = backLoaded && frontLoaded;
	const auto allUnread = (readTillId == _rootId)
		|| (fullLoaded && _list.empty());
	if (allUnread && fullLoaded) {
		// Should not happen too often unless the list is empty.
		return int(_list.size());
	} else if (frontLoaded && !_list.empty() && readTillId >= _list.front()) {
		// Always "count by local data" if read till the end.
		return 0;
	} else if (wasReadTillId == readTillId) {
		// Otherwise don't recount the same value over and over.
		return wasUnreadCountAfter;
	} else if (frontLoaded && !_list.empty() && readTillId >= _list.back()) {
		// And count by local data if it is available and read-till changed.
		return int(ranges::lower_bound(_list, readTillId, std::greater<>())
			- begin(_list));
	} else if (_list.empty()) {
		return std::nullopt;
	} else if (wasUnreadCountAfter.has_value()
		&& (frontLoaded || readTillId <= _list.front())
		&& (backLoaded || wasReadTillId >= _list.back())) {
		// Count how many were read since previous value.
		const auto from = ranges::lower_bound(
			_list,
			readTillId,
			std::greater<>());
		const auto till = ranges::lower_bound(
			from,
			end(_list),
			wasReadTillId,
			std::greater<>());
		return std::max(*wasUnreadCountAfter - int(till - from), 0);
	}
	return std::nullopt;
}

void RepliesList::requestUnreadCount() {
	if (MtsLink::hasChatId(_history->peer->id)) {
		return;
	}
	if (_reloadUnreadCountRequestId) {
		return;
	}
	const auto weak = base::make_weak(this);
	const auto session = &_history->session();
	const auto fullId = FullMsgId(_history->peer->id, _rootId);
	const auto apply = [weak, session, fullId](
			MsgId readTill,
			int unreadCount) {
		if (const auto strong = weak.get()) {
			strong->setInboxReadTill(readTill, unreadCount);
		}
		if (const auto root = session->data().message(fullId)) {
			if (const auto post = root->lookupDiscussionPostOriginal()) {
				post->setCommentsInboxReadTill(readTill);
			}
		}
	};
	_reloadUnreadCountRequestId = session->api().request(
		MTPmessages_GetDiscussionMessage(
			_history->peer->input(),
			MTP_int(_rootId))
	).done([=](const MTPmessages_DiscussionMessage &result) {
		if (weak) {
			_reloadUnreadCountRequestId = 0;
		}
		result.match([&](const MTPDmessages_discussionMessage &data) {
			session->data().processUsers(data.vusers());
			session->data().processChats(data.vchats());
			apply(
				data.vread_inbox_max_id().value_or_empty(),
				data.vunread_count().v);
		});
	}).send();
}

void RepliesList::readTill(not_null<HistoryItem*> item) {
	readTill(item->id, item);
}

std::optional<int> RepliesList::computeMtsLinkUnreadAfter(
		TimeId readDate) const {
	if (_skippedAfter != 0) {
		return std::nullopt; // The newest messages are not loaded.
	}
	auto result = 0;
	const auto peerId = _history->peer->id;
	for (const auto &id : _list) {
		if (id == _rootId) {
			continue;
		} else if (const auto item = _history->owner().message(peerId, id)) {
			if (!item->out() && item->date() > readDate) {
				++result;
			}
		}
	}
	return result;
}

void RepliesList::readTill(MsgId tillId) {
	readTill(tillId, _history->owner().message(_history->peer->id, tillId));
}

void RepliesList::readTill(
		MsgId tillId,
		HistoryItem *tillIdItem) {
	if (!IsServerMsgId(tillId)) {
		return;
	}
	const auto isMtsLink = MtsLink::hasChatId(_history->peer->id);
	const auto was = computeInboxReadTillFull();
	const auto now = tillId;
	if (!isMtsLink && now < was) {
		return;
	}
	const auto oldMtsReadDate = _mtsLinkInboxReadDate;
	if (isMtsLink
		&& tillIdItem
		&& tillIdItem->date() < _mtsLinkInboxReadDate) {
		// Not back (by the date, the ids are not ordered): the read till
		// an older message (scrolled up) made the newer ones unread on the
		// server again.
		return;
	}
	if (isMtsLink && tillIdItem) {
		setMtsLinkInboxReadDate(tillIdItem->date());
	}
	// MTS Link: counted by the dates (nullopt kept the old count on the
	// "scroll down" button, shown again when scrolled up).
	const auto unreadCount = isMtsLink
		? computeMtsLinkUnreadAfter(_mtsLinkInboxReadDate)
		: computeUnreadCountLocally(now);
	const auto fast = (tillIdItem && tillIdItem->out()) || !unreadCount.has_value();
	const auto changed = isMtsLink
		? (now != was)
		: (was < now);
	if (changed || (fast && now == was)) {
		setInboxReadTill(now, unreadCount);
		if (isMtsLink) {
			const auto rootFullId = FullMsgId(_history->peer->id, _rootId);
			if (const auto root = _history->owner().message(rootFullId)) {
				if (const auto views = root->Get<HistoryMessageViews>()) {
					root->setCommentsInboxReadTill(views->commentsMaxId);
				}
			}
			MtsLink::resetThreadEntryUnread(
				&_history->session(),
				_history->peer->id,
				_rootId);
			MtsLink::refreshThreadsMark(
				&_history->session(),
				_history->peer->id);
			auto threadUnread = 0;
			if (tillIdItem && oldMtsReadDate < tillIdItem->date()) {
				for (const auto &msgId : _list) {
					const auto fullId = FullMsgId(
						_history->peer->id, msgId);
					if (const auto msg = _history->owner().message(fullId)) {
						if (!msg->out()
							&& msg->date() > oldMtsReadDate
							&& msg->date() <= tillIdItem->date()) {
							++threadUnread;
						}
					}
				}
			}
			if (threadUnread > 0
				&& _history->unreadCountKnown()
				&& _history->unreadCount() > 0) {
				const auto newCount = std::max(
					0,
					_history->unreadCount() - threadUnread);
				_history->setUnreadCount(newCount);
				if (const auto last = _history->lastMessage()) {
					last->invalidateChatListEntry();
				}
			}
		} else {
			const auto rootFullId = FullMsgId(_history->peer->id, _rootId);
			if (const auto root = _history->owner().message(rootFullId)) {
				if (const auto post = root->lookupDiscussionPostOriginal()) {
					post->setCommentsInboxReadTill(now);
				}
			}
		}
		if (!_readRequestTimer.isActive()) {
			_readRequestTimer.callOnce(fast ? 0 : kReadRequestTimeout);
		} else if (fast && _readRequestTimer.remainingTime() > 0) {
			_readRequestTimer.callOnce(0);
		}
	}
	if (const auto topic = _history->peer->forumTopicFor(_rootId)) {
		Core::App().notifications().clearIncomingFromTopic(topic);
	}
}

void RepliesList::sendReadTillRequest() {
	if (MtsLink::hasChatId(_history->peer->id)) {
		if (_readRequestTimer.isActive()) {
			_readRequestTimer.cancel();
		}
		const auto mts = _history->session().account().mtsLinkSession();
		if (mts) {
			const auto chatId = MtsLink::peerIdToChatId(
				_history->peer->id);
			const auto tillId = computeInboxReadTillFull();
			auto mtsId = MtsLink::msgIdToMtsLinkId(
				_history->peer->id, tillId);
			// The call materials are local: the newest server message
			// of the thread is read instead, the list is newest first.
			const auto local = MtsLink::callMaterialMessages(
				_history->peer->id,
				_rootId);
			if (ranges::contains(local, tillId)) {
				mtsId = QString();
				for (const auto &msgId : _list) {
					if (!ranges::contains(local, msgId)) {
						mtsId = MtsLink::msgIdToMtsLinkId(
							_history->peer->id,
							msgId);
						break;
					}
				}
			}
			// Reading the newest shown reply reads the newest one on the
			// server too (deleted or not loaded yet), otherwise the server
			// keeps the thread unread.
			const auto lastChild = [&] {
				const auto parentId = MtsLink::msgIdToMtsLinkId(
					_history->peer->id,
					_rootId);
				const auto loaded = mts->messages()->newestThreadRawId(
					parentId);
				const auto known = MtsLink::threadLastChildId(
					_history->peer->id,
					_rootId);
				return (known.isEmpty()
					|| (!loaded.isEmpty()
						&& MtsLink::isNewerMessageId(loaded, known)))
					? loaded
					: known;
			}();
			if (!mtsId.isEmpty()
				&& !lastChild.isEmpty()
				&& lastChild != mtsId
				&& _skippedAfter == 0
				&& !_list.empty()
				&& _list.front() == tillId
				&& MtsLink::isNewerMessageId(lastChild, mtsId)) {
				mtsId = lastChild;
			}
			// A message being sent has a local id (not on the server).
			const auto tillItem = _history->owner().message(
				_history->peer->id,
				tillId);
			const auto sending = tillItem && tillItem->isSending();
			if (!chatId.isEmpty() && !mtsId.isEmpty() && !sending) {
				MtsLink::markReadRequestSent(chatId);
				mts->sending()->readMessage(chatId, mtsId);
			}
			if (tillItem) {
				setMtsLinkInboxReadDate(tillItem->date());
			}
		}
		return;
	}
	if (_readRequestTimer.isActive()) {
		_readRequestTimer.cancel();
	}
	const auto api = &_history->session().api();
	api->request(base::take(_readRequestId)).cancel();

	_readRequestId = api->request(MTPmessages_ReadDiscussion(
		_history->peer->input(),
		MTP_int(_rootId),
		MTP_int(computeInboxReadTillFull())
	)).done(crl::guard(this, [=] {
		_readRequestId = 0;
		reloadUnreadCountIfNeeded();
	})).send();
}

void RepliesList::reloadUnreadCountIfNeeded() {
	if (unreadCountKnown()) {
		return;
	} else if (inboxReadTillId() < computeInboxReadTillFull()) {
		_readRequestTimer.callOnce(0);
	} else {
		requestUnreadCount();
	}
}

bool RepliesList::canDeleteMyTopic() const {
	if (_skippedBefore != 0 || _skippedAfter != 0) {
		return false;
	}
	auto counter = 0;
	const auto owner = &_history->owner();
	const auto peerId = _history->peer->id;
	for (const auto &id : _list) {
		if (id == _rootId) {
			continue;
		} else if (const auto item = owner->message(peerId, id)) {
			if (!item->out() || ++counter > kMaxMessagesToDeleteMyTopic) {
				return false;
			}
		} else {
			return false;
		}
	}
	return true;
}

} // namespace Data
