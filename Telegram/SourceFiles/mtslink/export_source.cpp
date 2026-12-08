/*
This file is part of MTS Link Desktop,
the unofficial desktop client for MTS Link Chats,
based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/nicegram/nicegram-desktop/blob/master/LEGAL
*/
#include "mtslink/export_source.h"

#include "export/export_mtslink_source.h"
#include "mtslink/data_adapters.h"
#include "mtslink/session.h"
#include "mtslink/api/api_messages.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/data_channel.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_account.h"
#include "main/main_session.h"

#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

namespace MtsLink {
namespace {

namespace ExportData = Export::Data;

constexpr auto kPageLimit = 100;

[[nodiscard]] std::vector<ExportData::TextPart> ConvertText(
		const TextWithEntities &text) {
	using Type = ExportData::TextPart::Type;
	auto result = std::vector<ExportData::TextPart>();
	const auto &string = text.text;
	auto offset = 0;
	const auto addText = [&](int till) {
		if (till > offset) {
			result.push_back({
				.type = Type::Text,
				.text = string.mid(offset, till - offset).toUtf8(),
			});
			offset = till;
		}
	};
	for (const auto &entity : text.entities) {
		const auto start = entity.offset();
		const auto length = entity.length();
		if (start < offset
			|| length <= 0
			|| start + length > string.size()) {
			continue;
		}
		const auto type = [&] {
			switch (entity.type()) {
			case EntityType::Url: return Type::Url;
			case EntityType::CustomUrl: return Type::TextUrl;
			case EntityType::Email: return Type::Email;
			case EntityType::Hashtag: return Type::Hashtag;
			case EntityType::Cashtag: return Type::Cashtag;
			case EntityType::Mention: return Type::Mention;
			case EntityType::MentionName: return Type::MentionName;
			case EntityType::BotCommand: return Type::BotCommand;
			case EntityType::Phone: return Type::Phone;
			case EntityType::Bold:
			case EntityType::Semibold: return Type::Bold;
			case EntityType::Italic: return Type::Italic;
			case EntityType::Underline: return Type::Underline;
			case EntityType::StrikeOut: return Type::Strike;
			case EntityType::Code: return Type::Code;
			case EntityType::Pre: return Type::Pre;
			case EntityType::Blockquote: return Type::Blockquote;
			case EntityType::Spoiler: return Type::Spoiler;
			default: return Type::Text;
			}
		}();
		if (type == Type::Text) {
			continue;
		}
		addText(start);
		auto part = ExportData::TextPart{
			.type = type,
			.text = string.mid(start, length).toUtf8(),
		};
		if (type == Type::TextUrl || type == Type::Pre) {
			part.additional = entity.data().toUtf8();
		} else if (type == Type::MentionName) {
			// "userId.accessHash...": the user id only.
			part.additional = entity.data().section('.', 0, 0).toUtf8();
		}
		result.push_back(std::move(part));
		offset = start + length;
	}
	addText(string.size());
	return result;
}

[[nodiscard]] int32 ExportMsgId(const QString &uuid) {
	return int32(uuidToBareId(uuid) & 0x7FFFFFFFULL);
}

[[nodiscard]] PeerId AuthorPeerId(const QString &uuid) {
	return PeerId(::UserId(uuidToBareId(uuid)));
}

class ExportSource final
	: public Export::MtsLinkSource
	, public base::has_weak_ptr {
public:
	explicit ExportSource(not_null<PeerData*> peer);
	~ExportSource();

	void requestDialog(
		Fn<void(ExportData::DialogInfo info, ::UserId selfId)> done)
		override;
	void requestMessages(
		const QString &mediaFolder,
		bool threadComments,
		Fn<void(int loaded)> progress,
		Fn<void(ExportData::MessagesSlice all, bool ok)> done) override;
	void download(
		const QString &url,
		Fn<void(QByteArray part, int64 total)> data,
		Fn<void(bool ok)> done) override;
	void cancelDownload() override;

private:
	void requestPage(const QString &from);
	void pageLoaded(
		QList<Api::MessageData> messages,
		QList<Api::MemberProfile> profiles,
		QString rawLastId,
		int rawCount);
	void requestNextThread();
	void requestThreadPage(const QString &from);
	void threadPageLoaded(
		QList<Api::MessageData> messages,
		QList<Api::MemberProfile> profiles,
		QString rawLastId,
		int rawCount);
	void reportProgress();
	void finish(bool ok);
	[[nodiscard]] ExportData::Message convert(
		const Api::MessageData &message,
		std::vector<ExportData::Message> &extra);
	[[nodiscard]] ExportData::Message convertRoot(
		not_null<HistoryItem*> item);
	void addPeer(PeerId peerId);

	const base::weak_ptr<Main::Session> _session;
	const PeerId _peerId;
	// The chat: itself or the chat of the thread.
	PeerId _chatPeerId = 0;
	QString _chatId;
	// The thread: its root message.
	MsgId _rootId = 0;
	QString _parentId;
	QString _selfId;

	QString _mediaFolder;
	bool _threadComments = false;
	// The roots of the threads to load and the loaded comments (by root).
	std::vector<QString> _threadRoots;
	int _threadIndex = 0;
	QHash<QString, std::vector<Api::MessageData>> _comments;
	int _commentsCount = 0;
	Fn<void(int)> _progress;
	Fn<void(ExportData::MessagesSlice, bool)> _done;
	std::vector<Api::MessageData> _loaded;
	QHash<QString, Api::MemberProfile> _profiles;
	ExportData::ParseMediaContext _context;
	ExportData::MessagesSlice _result;

	std::unique_ptr<QNetworkAccessManager> _manager;
	QPointer<QNetworkReply> _reply;

};

ExportSource::ExportSource(not_null<PeerData*> peer)
: _session(&peer->session())
, _peerId(peer->id)
, _chatPeerId(peer->id) {
	if (isThreadPeer(_peerId)) {
		const auto [parentPeerId, rootId] = threadParentInfo(_peerId);
		_chatPeerId = parentPeerId;
		_rootId = rootId;
		_parentId = msgIdToMtsLinkId(parentPeerId, rootId);
	}
	_chatId = peerIdToChatId(_chatPeerId);
	if (const auto mts = peer->session().account().mtsLinkSession()) {
		_selfId = mts->userId();
	}
}

ExportSource::~ExportSource() {
	cancelDownload();
}

void ExportSource::requestDialog(
		Fn<void(ExportData::DialogInfo info, ::UserId selfId)> done) {
	const auto session = _session.get();
	auto info = ExportData::DialogInfo();
	info.peerId = _peerId;
	if (!session) {
		done(std::move(info), ::UserId());
		return;
	}
	const auto peer = session->data().peer(_peerId);
	info.name = peer->name().toUtf8();
	info.colorIndex = peer->colorIndex();
	info.input = peer->input();
	using Type = ExportData::DialogInfo::Type;
	info.type = [&] {
		if (_rootId) {
			return Type::PrivateSupergroup;
		}
		switch (chatTypeForPeer(_chatPeerId)) {
		case ChatType::Dialog: return Type::Personal;
		case ChatType::Favorites: return Type::Self;
		case ChatType::Channel: return Type::PrivateChannel;
		default: return Type::PrivateSupergroup;
		}
	}();
	LOG(("MtsLink Export: chat %1, thread [%2], type %3"
		).arg(_chatId
		).arg(_parentId
		).arg(int(info.type)));
	done(std::move(info), peerToUser(session->userPeerId()));
}

void ExportSource::requestMessages(
		const QString &mediaFolder,
		bool threadComments,
		Fn<void(int loaded)> progress,
		Fn<void(ExportData::MessagesSlice all, bool ok)> done) {
	_mediaFolder = mediaFolder;
	_threadComments = threadComments && !_rootId;
	_threadRoots.clear();
	_threadIndex = 0;
	_comments.clear();
	_commentsCount = 0;
	_progress = std::move(progress);
	_done = std::move(done);
	_loaded.clear();
	_profiles.clear();
	_context = ExportData::ParseMediaContext();
	if (const auto session = _session.get()) {
		_context.selfPeerId = session->userPeerId();
	}
	_result = ExportData::MessagesSlice();
	if (_chatId.isEmpty() || (_rootId && _parentId.isEmpty())) {
		LOG(("MtsLink Export: no chat for %1").arg(_peerId.value));
		finish(false);
		return;
	}
	requestPage(QString());
}

void ExportSource::requestPage(const QString &from) {
	const auto session = _session.get();
	const auto mts = session
		? session->account().mtsLinkSession()
		: nullptr;
	if (!mts || !mts->messages()) {
		finish(false);
		return;
	}
	const auto weak = base::make_weak(this);
	const auto done = [=](
			QList<Api::MessageData> messages,
			QList<Api::MemberProfile> profiles,
			QString rawLastId,
			int rawCount) {
		if (const auto strong = weak.get()) {
			strong->pageLoaded(
				std::move(messages),
				std::move(profiles),
				rawLastId,
				rawCount);
		}
	};
	if (_rootId) {
		mts->messages()->loadThread(
			_chatId,
			_parentId,
			from,
			false,
			kPageLimit,
			done);
	} else {
		mts->messages()->loadBefore(_chatId, from, kPageLimit, done);
	}
}

void ExportSource::pageLoaded(
		QList<Api::MessageData> messages,
		QList<Api::MemberProfile> profiles,
		QString rawLastId,
		int rawCount) {
	if (rawCount < 0) {
		LOG(("MtsLink Export: page failed after %1 messages"
			).arg(_loaded.size()));
		finish(false);
		return;
	}
	for (auto &profile : profiles) {
		_profiles.insert(profile.userId, std::move(profile));
	}
	for (auto &message : messages) {
		_loaded.push_back(std::move(message));
	}
	reportProgress();
	if (rawCount >= kPageLimit && !rawLastId.isEmpty()) {
		requestPage(rawLastId);
	} else if (_threadComments) {
		for (const auto &message : _loaded) {
			if (message.threadChildrenCount > 0) {
				_threadRoots.push_back(message.id);
			}
		}
		LOG(("MtsLink Export: %1 messages, %2 threads with comments"
			).arg(_loaded.size()
			).arg(_threadRoots.size()));
		requestNextThread();
	} else {
		finish(true);
	}
}

void ExportSource::reportProgress() {
	if (_progress) {
		_progress(int(_loaded.size()) + _commentsCount);
	}
}

void ExportSource::requestNextThread() {
	if (_threadIndex >= int(_threadRoots.size())) {
		finish(true);
		return;
	}
	requestThreadPage(QString());
}

void ExportSource::requestThreadPage(const QString &from) {
	const auto session = _session.get();
	const auto mts = session
		? session->account().mtsLinkSession()
		: nullptr;
	if (!mts || !mts->messages()) {
		finish(false);
		return;
	}
	const auto weak = base::make_weak(this);
	mts->messages()->loadThread(
		_chatId,
		_threadRoots[_threadIndex],
		from,
		false,
		kPageLimit,
		[=](
				QList<Api::MessageData> messages,
				QList<Api::MemberProfile> profiles,
				QString rawLastId,
				int rawCount) {
			if (const auto strong = weak.get()) {
				strong->threadPageLoaded(
					std::move(messages),
					std::move(profiles),
					rawLastId,
					rawCount);
			}
		});
}

void ExportSource::threadPageLoaded(
		QList<Api::MessageData> messages,
		QList<Api::MemberProfile> profiles,
		QString rawLastId,
		int rawCount) {
	const auto root = _threadRoots[_threadIndex];
	if (rawCount < 0) {
		// The thread failed: exported without its comments.
		LOG(("MtsLink Export: comments of %1 failed").arg(root));
		++_threadIndex;
		requestNextThread();
		return;
	}
	for (auto &profile : profiles) {
		_profiles.insert(profile.userId, std::move(profile));
	}
	auto &list = _comments[root];
	for (auto &message : messages) {
		list.push_back(std::move(message));
		++_commentsCount;
	}
	reportProgress();
	if (rawCount >= kPageLimit && !rawLastId.isEmpty()) {
		requestThreadPage(rawLastId);
	} else {
		++_threadIndex;
		requestNextThread();
	}
}

void ExportSource::addPeer(PeerId peerId) {
	if (!peerId || _result.peers.contains(peerId)) {
		return;
	}
	const auto session = _session.get();
	auto user = ExportData::User();
	user.bareId = peerToUser(peerId).bare;
	user.info.userId = peerToUser(peerId);
	const auto uuid = userBareIdToUuid(user.bareId);
	const auto profile = _profiles.constFind(uuid);
	const auto loaded = session
		? session->data().userLoaded(peerToUser(peerId))
		: nullptr;
	if (profile != _profiles.cend()
		&& !(profile->firstName.isEmpty() && profile->lastName.isEmpty())) {
		user.info.firstName = profile->firstName.toUtf8();
		user.info.lastName = profile->lastName.toUtf8();
	} else if (profile != _profiles.cend()
		&& !profile->displayName.isEmpty()) {
		user.info.firstName = profile->displayName.toUtf8();
	} else if (loaded && !loaded->name().isEmpty()) {
		user.info.firstName = loaded->name().toUtf8();
	} else {
		user.info.firstName = "Deleted Account";
	}
	user.colorIndex = loaded
		? loaded->colorIndex()
		: uint8(user.bareId % 7);
	user.info.colorIndex = user.colorIndex;
	user.isSelf = session && (peerId == session->userPeerId());
	_result.peers.emplace(peerId, ExportData::Peer{ .data = user });
}

ExportData::Message ExportSource::convert(
		const Api::MessageData &message,
		std::vector<ExportData::Message> &extra) {
	const auto session = _session.get();
	auto result = ExportData::Message();
	result.id = ExportMsgId(message.id);
	result.date = TimeId(message.createdAt / 1000);
	if (message.updatedAt > message.createdAt + 1000) {
		result.edited = TimeId(message.updatedAt / 1000);
	}
	result.fromId = AuthorPeerId(message.authorId);
	result.peerId = _peerId;
	result.selfId = session ? session->userPeerId() : PeerId();
	result.out = !_selfId.isEmpty() && (message.authorId == _selfId);
	addPeer(result.fromId);
	if (!message.repliedMessageId.isEmpty()) {
		result.replyToMsgId = ExportMsgId(message.repliedMessageId);
	}
	if (message.forward) {
		result.forwarded = true;
		result.forwardedFromId = AuthorPeerId(message.forward->authorId);
		result.forwardedDate = TimeId(message.forward->createdAt / 1000);
		addPeer(result.forwardedFromId);
	}
	auto text = session
		? parseMentionedText(
			message.text,
			message.markdown,
			message.mentions,
			session)
		: TextWithEntities{ message.text };
	if (text.text.isEmpty() && message.type == MessageType::Call) {
		text.text = u"Звонок"_q;
	}
	result.text = ConvertText(text);
	auto index = 0;
	for (const auto &file : message.files) {
		auto media = ExportData::ParseMtsLinkFile(
			_context,
			ExportData::MtsLinkFileInfo{
				.id = uuidToBareId(file.id),
				.url = exportFileUrl(file.id),
				.name = file.name,
				.mime = file.mime,
				.size = file.size,
				.width = file.width,
				.height = file.height,
				.voice = file.voice,
				.duration = file.duration,
			},
			_mediaFolder,
			result.date);
		if (!index++) {
			result.media = std::move(media);
		} else {
			// The other files of the message: one by one after it.
			auto part = ExportData::Message();
			part.id = result.id + index - 1;
			part.date = result.date;
			part.fromId = result.fromId;
			part.peerId = result.peerId;
			part.selfId = result.selfId;
			part.out = result.out;
			part.media = std::move(media);
			extra.push_back(std::move(part));
		}
	}
	return result;
}

ExportData::Message ExportSource::convertRoot(not_null<HistoryItem*> item) {
	auto result = ExportData::Message();
	result.id = int32(item->id.bare & 0x7FFFFFFF);
	result.date = item->date();
	result.fromId = item->from()->id;
	result.peerId = _peerId;
	result.selfId = item->history()->session().userPeerId();
	result.out = item->out();
	result.text = ConvertText(item->originalText());
	addPeer(result.fromId);
	return result;
}

void ExportSource::finish(bool ok) {
	const auto done = base::take(_done);
	if (!done) {
		return;
	}
	if (!ok) {
		done(ExportData::MessagesSlice(), false);
		return;
	}
	// The pages are from the newest messages: from the oldest ones here.
	ranges::stable_sort(_loaded, std::less<>(), &Api::MessageData::createdAt);
	if (_rootId) {
		if (const auto session = _session.get()) {
			if (const auto root = session->data().message(
					_chatPeerId,
					_rootId)) {
				_result.list.push_back(convertRoot(root));
			}
		}
	}
	const auto push = [&](const Api::MessageData &message, int32 rootId) {
		auto extra = std::vector<ExportData::Message>();
		auto converted = convert(message, extra);
		if (rootId && !converted.replyToMsgId) {
			// A comment: shown as a reply to the message of its thread.
			converted.replyToMsgId = rootId;
		}
		_result.list.push_back(std::move(converted));
		for (auto &part : extra) {
			_result.list.push_back(std::move(part));
		}
	};
	for (const auto &message : _loaded) {
		push(message, 0);
		auto i = _comments.find(message.id);
		if (i == _comments.end()) {
			continue;
		}
		auto &comments = i.value();
		ranges::stable_sort(
			comments,
			std::less<>(),
			&Api::MessageData::createdAt);
		const auto rootId = ExportMsgId(message.id);
		for (const auto &comment : comments) {
			push(comment, rootId);
		}
	}
	_comments.clear();
	LOG(("MtsLink Export: %1 messages of %2 (%3 comments), %4 peers"
		).arg(_result.list.size()
		).arg(_chatId
		).arg(_commentsCount
		).arg(_result.peers.size()));
	_loaded.clear();
	done(base::take(_result), true);
}

void ExportSource::download(
		const QString &url,
		Fn<void(QByteArray part, int64 total)> data,
		Fn<void(bool ok)> done) {
	cancelDownload();
	if (!_manager) {
		_manager = std::make_unique<QNetworkAccessManager>();
	}
	auto request = QNetworkRequest(QUrl(url));
	auto cookies = QStringList();
	for (const auto &cookie : fileAuthCookies()) {
		cookies.push_back(QString::fromLatin1(cookie.name())
			+ '='
			+ QString::fromLatin1(cookie.value()));
	}
	request.setRawHeader("Cookie", cookies.join(u"; "_q).toLatin1());
	request.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::NoLessSafeRedirectPolicy);
	const auto reply = _manager->get(request);
	_reply = reply;
	const auto total = [=] {
		return reply->header(
			QNetworkRequest::ContentLengthHeader).toLongLong();
	};
	QObject::connect(reply, &QNetworkReply::readyRead, [=] {
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		if (status >= 300 && status < 400) {
			return;
		}
		data(reply->readAll(), total());
	});
	QObject::connect(reply, &QNetworkReply::finished, [=] {
		reply->deleteLater();
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		const auto ok = (reply->error() == QNetworkReply::NoError)
			&& (status >= 200 && status < 300);
		if (ok) {
			if (const auto rest = reply->readAll(); !rest.isEmpty()) {
				data(rest, total());
			}
		} else {
			LOG(("MtsLink Export: file failed, status %1, error %2"
				).arg(status
				).arg(int(reply->error())));
		}
		done(ok);
	});
}

void ExportSource::cancelDownload() {
	if (const auto reply = base::take(_reply)) {
		reply->abort();
	}
}

} // namespace

std::shared_ptr<Export::MtsLinkSource> MakeExportSource(
		not_null<PeerData*> peer) {
	// Released by the export thread: destroyed on the main one.
	return std::shared_ptr<ExportSource>(
		new ExportSource(peer),
		[](ExportSource *source) {
			crl::on_main([=] { delete source; });
		});
}

} // namespace MtsLink
