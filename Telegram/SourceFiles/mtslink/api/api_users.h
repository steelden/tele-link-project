/*
This file is part of MTS Link Desktop,
based on Telegram Desktop.
*/
#pragma once

#include "mtslink/api/api_messages.h"

#include <QObject>
#include <QHash>

namespace MtsLink {
class Rpc;
} // namespace MtsLink

namespace MtsLink::Api {

class Users final : public QObject {
	Q_OBJECT

public:
	explicit Users(Rpc *rpc, QObject *parent = nullptr);

	void loadMember(const UserId &userId, const QString &organizationId);
	void loadOrganizationMembers(
		const QString &organizationId,
		int offset = 0,
		int limit = 100);
	void loadChatMembers(const ChatId &chatId);
	// The members of a chat by the name, done(profiles): the big chats
	// have more members than the first page of loadChatMembers.
	void searchChatMembers(
		const ChatId &chatId,
		const QString &query,
		int limit,
		std::function<void(QList<MemberProfile>)> done);
	// Organization members by name / email, done(profiles).
	void searchMembers(
		const QString &query,
		int offset,
		int limit,
		std::function<void(QList<MemberProfile>)> done,
		const QStringList &excludeUserIds = {});
	void loadPresence(const UserId &userId, const QString &organizationId);

	[[nodiscard]] MemberProfile cachedProfile(const UserId &userId) const;
	void cacheProfiles(const QList<MemberProfile> &profiles);

Q_SIGNALS:
	void memberLoaded(const MemberProfile &profile);
	void membersLoaded(const QList<MemberProfile> &members);
	void chatMembersLoaded(
		const ChatId &chatId,
		const QList<MemberProfile> &members);
	void presenceLoaded(
		const UserId &userId,
		MemberPresence presence,
		bool inCall);

private:
	Rpc *_rpc = nullptr;
	QHash<UserId, MemberProfile> _cache;
};

} // namespace MtsLink::Api
