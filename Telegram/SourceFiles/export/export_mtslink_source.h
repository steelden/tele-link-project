/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "export/data/export_data_types.h"

namespace Export {

// MTS Link: the data of the exported chat (not by MTP). All the methods are
// called on the main thread, the callbacks are called there too.
class MtsLinkSource {
public:
	virtual ~MtsLinkSource() = default;

	// The chat itself and the id of me.
	virtual void requestDialog(
		Fn<void(Data::DialogInfo info, UserId selfId)> done) = 0;

	// All the messages, from the oldest one, with their authors (an empty
	// list on a failure). The progress is the count of the loaded ones.
	virtual void requestMessages(
		const QString &mediaFolder,
		bool threadComments,
		Fn<void(int loaded)> progress,
		Fn<void(Data::MessagesSlice all, bool ok)> done) = 0;

	// A file by its url: its parts, then done(ok).
	virtual void download(
		const QString &url,
		Fn<void(QByteArray part, int64 total)> data,
		Fn<void(bool ok)> done) = 0;
	virtual void cancelDownload() = 0;
};

} // namespace Export
