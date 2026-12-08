/*
This file is part of MTS Link Desktop,
the unofficial desktop client for MTS Link Chats,
based on Telegram Desktop.

For license and copyright information please follow this link:
https://github.com/nicegram/nicegram-desktop/blob/master/LEGAL
*/
#pragma once

class PeerData;

namespace Export {
class MtsLinkSource;
} // namespace Export

namespace MtsLink {

// The export of a chat or a thread: its messages and files by MTS Link.
[[nodiscard]] std::shared_ptr<Export::MtsLinkSource> MakeExportSource(
	not_null<PeerData*> peer);

} // namespace MtsLink
