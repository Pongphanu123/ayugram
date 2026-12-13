// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/data/messages_storage.h"

#include "ayu/data/ayu_database.h"
#include "ayu/utils/ayu_mapper.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/unixtime.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "main/main_session.h"
#include "settings.h"

namespace AyuMessages {

template<typename DerivedMessage>
std::vector<AyuMessageBase> convertToBase(const std::vector<DerivedMessage> &messages) {
	std::vector<AyuMessageBase> based;
	based.reserve(messages.size());
	for (const auto &msg : messages) {
		based.push_back(static_cast<AyuMessageBase>(msg));
	}
	return based;
}

namespace {

constexpr auto kMaxSnapshotFileSize = qint64(100) * 1024 * 1024;

[[nodiscard]] QString SnapshotDir(ID userId) {
	return cWorkingDir()
		+ u"tdata/ayu_history_media/"_q
		+ QString::number(userId)
		+ u"/"_q;
}

[[nodiscard]] QString SnapshotPath(
		const AyuMessageBase &message,
		uint64 oldMediaId,
		const QString &ext) {
	const auto dir = SnapshotDir(message.userId);
	QDir().mkpath(dir);
	const auto suffix = ext.isEmpty() ? u"bin"_q : ext;
	const auto fileName = QStringLiteral("%1_%2_%3_%4.%5")
		.arg(QString::number(message.dialogId))
		.arg(QString::number(message.messageId))
		.arg(QString::number(message.entityCreateDate))
		.arg(QString::number(oldMediaId))
		.arg(suffix);
	return dir + fileName;
}

bool WriteSnapshotBytes(const QString &dest, const QByteArray &bytes) {
	QFile file(dest);
	if (!file.open(QIODevice::WriteOnly)
		|| file.write(bytes) != bytes.size()
		|| !file.flush()) {
		file.close();
		QFile::remove(dest);
		return false;
	}
	file.close();
	return true;
}

void FillMediaSnapshot(
		not_null<HistoryItem*> item,
		AyuMessageBase &message) {
	message.mediaPath.clear();
	message.hqThumbPath.clear();
	message.documentType = static_cast<int>(AyuMediaKind::None);
	message.mimeType.clear();

	const auto media = item->media();
	if (!media || media->ttlSeconds() > 0) {
		return;
	}

	if (const auto photo = media->photo()) {
		const auto view = photo->createMediaView();
		if (view && view->loaded()) {
			const auto isVideo = photo->hasVideo()
				&& !view->videoContent(Data::PhotoSize::Large).isEmpty();
			const auto dest = SnapshotPath(
				message,
				static_cast<uint64>(photo->id),
				isVideo ? u"mp4"_q : u"jpg"_q);
			if (!QFileInfo::exists(dest) && !view->saveToFile(dest)) {
				QFile::remove(dest);
				return;
			}
			message.mediaPath = dest.toStdString();
			message.documentType = static_cast<int>(AyuMediaKind::Photo);
			return;
		}
		auto bytes = view
			? view->imageBytes(Data::PhotoSize::Thumbnail)
			: QByteArray();
		if (bytes.isEmpty() && view) {
			bytes = view->imageBytes(Data::PhotoSize::Small);
		}
		if (bytes.isEmpty()) {
			bytes = photo->inlineThumbnailBytes();
		}
		if (!bytes.isEmpty()) {
			const auto dest = SnapshotPath(
				message,
				static_cast<uint64>(photo->id),
				u"jpg"_q);
			if (!QFileInfo::exists(dest)
				&& !WriteSnapshotBytes(dest, bytes)) {
				return;
			}
			message.mediaPath = dest.toStdString();
			message.documentType = static_cast<int>(AyuMediaKind::PhotoThumb);
		}
		return;
	}

	const auto doc = media->document();
	if (!doc
		|| doc->sticker()
		|| doc->isVoiceMessage()
		|| doc->isVideoMessage()) {
		return;
	}
	const auto suffix = QFileInfo(doc->filename()).suffix().toLower();
	const auto ext = suffix.isEmpty() ? u"bin"_q : suffix;
	const auto mime = doc->mimeString().toStdString();
	const auto setFile = [&](const QString &dest, AyuMediaKind kind) {
		message.mediaPath = dest.toStdString();
		message.documentType = static_cast<int>(kind);
		message.mimeType = mime;
	};

	const auto srcPath = doc->filepath(true);
	if (!srcPath.isEmpty()
		&& QFileInfo::exists(srcPath)
		&& QFileInfo(srcPath).size() <= kMaxSnapshotFileSize) {
		const auto dest = SnapshotPath(message, doc->id, ext);
		if (QFileInfo::exists(dest)) {
			setFile(dest, AyuMediaKind::DocumentFile);
			return;
		}
		if (QFile::copy(srcPath, dest)) {
			setFile(dest, AyuMediaKind::DocumentFile);
			return;
		}
		QFile::remove(dest);
	}

	if (const auto view = doc->activeMediaView()) {
		const auto bytes = view->bytes();
		if (!bytes.isEmpty() && bytes.size() <= kMaxSnapshotFileSize) {
			const auto dest = SnapshotPath(message, doc->id, ext);
			if (QFileInfo::exists(dest)
				|| WriteSnapshotBytes(dest, bytes)) {
				setFile(dest, AyuMediaKind::DocumentFile);
				return;
			}
		}
		const auto thumb = view->videoThumbnailContent();
		if (!thumb.isEmpty()) {
			const auto dest = SnapshotPath(message, doc->id, u"jpg"_q);
			if (QFileInfo::exists(dest)
				|| WriteSnapshotBytes(dest, thumb)) {
				setFile(dest, AyuMediaKind::DocThumb);
			}
		}
	}
}

void RemoveSnapshotFiles(const std::vector<std::string> &paths) {
	for (const auto &path : paths) {
		if (!path.empty() && path != "/") {
			QFile::remove(QString::fromStdString(path));
		}
	}
}

} // namespace

void map(not_null<HistoryItem*> item, AyuMessageBase &message) {
	const ID userId = item->history()->owner().session().userId().bare & PeerId::kChatTypeMask;

	message.userId = userId;
	message.dialogId = getDialogIdFromPeer(item->history()->peer);
	message.groupedId = item->groupId().raw();
	message.peerId = item->history()->peer->id.value & PeerId::kChatTypeMask;
	message.fromId = item->from()->id.value & PeerId::kChatTypeMask;
	if (item->topic()) {
		message.topicId = item->topicRootId().bare;
	} else {
		message.topicId = 0;
	}
	message.messageId = item->id.bare;
	message.date = item->date();
	message.flags = AyuMapper::mapItemFlagsToMTPFlags(item);

	if (const auto edited = item->Get<HistoryMessageEdited>()) {
		message.editDate = edited->date;
	} else {
		message.editDate = base::unixtime::now();
	}

	message.views = item->viewsCount();
	message.fwdFlags = 0;
	message.fwdFromId = 0;
	// message.fwdName
	message.fwdDate = 0;
	// message.fwdPostAuthor
	if (const auto msgsigned = item->Get<HistoryMessageSigned>()) {
		message.postAuthor = msgsigned->author.toStdString();
	}
	message.replyFlags = 0;
	message.replyMessageId = 0;
	message.replyPeerId = 0;
	message.replyTopId = 0;
	message.replyForumTopic = false;
	// message.replySerialized
	// message.replyMarkupSerialized
	message.entityCreateDate = base::unixtime::now();

	auto serializedText = AyuMapper::serializeTextWithEntities(item);
	message.text = serializedText.first;
	message.textEntities = serializedText.second;

	FillMediaSnapshot(item, message);
	// message.hqThumbPath
	// message.documentSerialized
	// message.thumbsSerialized
	// message.documentAttributesSerialized
}

void addEditedMessage(not_null<HistoryItem *> item) {
	EditedMessage message;
	map(item, message);

	if (message.text.empty()
		&& message.documentType == static_cast<int>(AyuMediaKind::None)) {
		return;
	}

	AyuDatabase::addEditedMessage(message);
}

std::vector<AyuMessageBase> getEditedMessages(not_null<HistoryItem*> item, ID minId, ID maxId, int totalLimit) {
	const ID userId = item->history()->owner().session().userId().bare & PeerId::kChatTypeMask;
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	const auto msgId = item->id.bare;

	return convertToBase(AyuDatabase::getEditedMessages(userId, dialogId, msgId, minId, maxId, totalLimit));
}

bool hasRevisions(not_null<HistoryItem*> item) {
	const ID userId = item->history()->owner().session().userId().bare & PeerId::kChatTypeMask;
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	const auto msgId = item->id.bare;

	return AyuDatabase::hasRevisions(userId, dialogId, msgId);
}

void addDeletedMessage(not_null<HistoryItem*> item) {
	DeletedMessage message;
	map(item, message);

	if (message.text.empty()
		&& message.documentType == static_cast<int>(AyuMediaKind::None)) {
		return;
	}

	AyuDatabase::addDeletedMessage(message);
}

std::vector<AyuMessageBase>
getDeletedMessages(not_null<PeerData*> peer, ID topicId, ID minId, ID maxId, int totalLimit, const QString &searchQuery) {
	const ID userId = peer->session().userId().bare & PeerId::kChatTypeMask;
	return convertToBase(
		AyuDatabase::getDeletedMessages(userId, getDialogIdFromPeer(peer), topicId, minId, maxId, totalLimit, searchQuery.toStdString()));
}

bool hasDeletedMessages(not_null<PeerData*> peer, ID topicId) {
	const ID userId = peer->session().userId().bare & PeerId::kChatTypeMask;
	return AyuDatabase::hasDeletedMessages(userId, getDialogIdFromPeer(peer), topicId);
}

void removeDeletedMessage(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	const ID userId = peer->session().userId().bare & PeerId::kChatTypeMask;
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto paths = AyuDatabase::getDeletedMediaPathsByMessage(
		userId,
		dialogId,
		item->id.bare);
	AyuDatabase::removeDeletedMessage(userId, dialogId, item->id.bare);
	RemoveSnapshotFiles(paths);
}

void clearDeletedMessages(not_null<PeerData*> peer, ID topicId) {
	const ID userId = peer->session().userId().bare & PeerId::kChatTypeMask;
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto paths = AyuDatabase::getDeletedMediaPathsByTopic(
		userId,
		dialogId,
		topicId);
	AyuDatabase::clearDeletedMessages(userId, dialogId, topicId);
	RemoveSnapshotFiles(paths);
}

}
