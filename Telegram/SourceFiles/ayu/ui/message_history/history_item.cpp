// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/ui/message_history/history_item.h"

#include "history/history_item.h"
#include "api/api_text_entities.h"
#include "ayu/data/entities.h"
#include "ayu/ui/message_history/history_inner.h"
#include "ayu/utils/ayu_mapper.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "core/click_handler_types.h"
#include "core/file_location.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_file_origin.h"
#include "data/data_forum_topic.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/view/history_view_element.h"
#include "main/main_session.h"
#include "ui/basic_click_handlers.h"
#include "ui/image/image_location_factory.h"
#include "ui/image/image_prepare.h"
#include "ui/text/text_utilities.h"

#include <QtCore/QFileInfo>

namespace MessageHistory {

OwnedItem::OwnedItem(std::nullptr_t) {
}

OwnedItem::OwnedItem(
	not_null<HistoryView::ElementDelegate*> delegate,
	not_null<HistoryItem*> data)
	: _data(data), _view(_data->createView(delegate)) {
}

OwnedItem::OwnedItem(OwnedItem &&other)
	: _data(base::take(other._data)), _view(base::take(other._view)) {
}

OwnedItem &OwnedItem::operator=(OwnedItem &&other) {
	_data = base::take(other._data);
	_view = base::take(other._view);
	return *this;
}

OwnedItem::~OwnedItem() {
	clearView();
	if (_data) {
		_data->destroy();
	}
}

void OwnedItem::refreshView(
	not_null<HistoryView::ElementDelegate*> delegate) {
	_view = _data->createView(delegate);
}

void OwnedItem::clearView() {
	_view = nullptr;
}

namespace {

[[nodiscard]] uint64 DeterministicSnapshotId(ID fakeId, uint64 salt) {
	auto x = static_cast<uint64>(fakeId) + salt;
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	x ^= (x >> 31);
	return x ? x : 1;
}

} // namespace

void GenerateItems(
	not_null<HistoryView::ElementDelegate*> delegate,
	not_null<History*> history,
	AyuMessageBase message,
	Fn<void(OwnedItem item, TimeId sentDate, MsgId)> callback) {
	PeerData *from = history->owner().userLoaded(message.fromId);
	if (!from) {
		from = history->owner().channelLoaded(message.fromId);
	}
	if (!from) {
		from = reinterpret_cast<PeerData*>(history->owner().chatLoaded(message.fromId));
	}
	const auto date = message.entityCreateDate;
	const auto addPart = [&](
		not_null<HistoryItem*> item,
		TimeId sentDate = 0,
		MsgId realId = MsgId())
	{
		return callback(OwnedItem(delegate, item), sentDate, realId);
	};

	const auto makeFields = [&]() -> HistoryItemCommonFields
	{
		base::flags<MessageFlag> flags = MessageFlag::AdminLogEntry;
		if (from) {
			flags |= MessageFlag::HasFromId;
		} else {
			flags |= MessageFlag::HasPostAuthor;
		}
		if (!message.postAuthor.empty()) {
			flags |= MessageFlag::HasPostAuthor;
		}

		return HistoryItemCommonFields{
			.id = history->nextNonHistoryEntryId(),
			.flags = flags,
			.from = from ? from->id : 0,
			.date = date,
			.postAuthor = !message.postAuthor.empty()
				? QString::fromStdString(message.postAuthor)
				: from
					? QString()
					: QString("unknown user: %1").arg(message.fromId),
		};
	};

	const auto makeSimpleTextMessage = [&](TextWithEntities &&text)
	{
		return history->makeMessage(
			makeFields(),
			std::move(text),
			MTP_messageMediaEmpty());
	};

	const auto addSimpleTextMessage = [&](TextWithEntities &&text)
	{
		addPart(makeSimpleTextMessage(std::move(text)));
	};

	const auto text = QString::fromStdString(message.text);
	auto textAndEntities = Ui::Text::WithEntities(text);
	const auto entities = AyuMapper::deserializeTextWithEntities(message.textEntities);
	textAndEntities.entities = Api::EntitiesFromMTP(&history->session(), entities.v);

	const auto addMediaMessage = [&]() -> bool {
		const auto kind = static_cast<AyuMediaKind>(message.documentType);
		const auto mediaPath = QString::fromStdString(message.mediaPath);
		if (mediaPath.isEmpty() || !QFileInfo::exists(mediaPath)) {
			return false;
		}
		if (kind == AyuMediaKind::Photo
			|| kind == AyuMediaKind::PhotoThumb) {
			const auto image = Images::Read({ .path = mediaPath }).image;
			if (image.isNull()) {
				return false;
			}
			const auto localImage = Images::FromImageInMemory(
				image,
				"PNG");
			const auto photoDate = date > 0
				? date
				: base::unixtime::now();
			const auto photo = history->session().data().photo(
				DeterministicSnapshotId(message.fakeId, 1),
				uint64(0),
				QByteArray(),
				photoDate,
				0,
				false,
				QByteArray(),
				ImageWithLocation{},
				localImage,
				localImage,
				ImageWithLocation{},
				ImageWithLocation{},
				crl::time(0));
			addPart(history->makeMessage(
				makeFields(),
				photo,
				textAndEntities));
			return true;
		}
		if (kind == AyuMediaKind::DocumentFile
			|| kind == AyuMediaKind::DocThumb) {
			const auto info = QFileInfo(mediaPath);
			const auto doc = history->session().data().document(
				DeterministicSnapshotId(message.fakeId, 2));
			doc->size = info.size();
			doc->date = date;
			if (!message.mimeType.empty()) {
				doc->setMimeString(
					QString::fromStdString(message.mimeType));
			}
			doc->setLocation(Core::FileLocation(mediaPath));
			addPart(history->makeMessage(
				makeFields(),
				doc,
				textAndEntities));
			return true;
		}
		return false;
	};

	if (!addMediaMessage()) {
		addSimpleTextMessage(std::move(textAndEntities));
	}
}

} // namespace MessageHistory
