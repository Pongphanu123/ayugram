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
#include "base/weak_ptr.h"
#include "data/data_document.h"
#include "data/data_file_origin.h"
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

#include <memory>
#include <optional>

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

struct PendingSnapshotDownload {
	enum class Kind { Document, Photo };

	Kind kind = Kind::Document;
	Main::Session *session = nullptr;
	DocumentData *document = nullptr;
	PhotoData *photo = nullptr;
	// Row identity for the deferred DB media update.
	ID userId = 0;
	ID dialogId = 0;
	int messageId = 0;
	int entityCreateDate = 0;
	Data::FileOrigin origin;
	QString destPath;
	QString tempPath;
	qint64 expectedSize = 0;
	std::string mimeType;
	std::vector<char> attributesSerialized;
};

[[nodiscard]] bool FileHasExactSize(const QString &path, qint64 expectedSize) {
	const auto info = QFileInfo(path);
	return !path.isEmpty()
		&& info.isFile()
		&& info.size() == expectedSize;
}

struct DocumentDownloadState {
	base::weak_ptr<Main::Session> weakSession;
	DocumentId documentId = 0;
	qint64 expectedSize = 0;
	QString tempPath;
	QString destPath;
	ID userId = 0;
	ID dialogId = 0;
	int messageId = 0;
	int entityCreateDate = 0;
	std::string mimeType;
	std::vector<char> attributesSerialized;
	rpl::lifetime lifetime;
	bool finished = false;
};

void CompleteDocumentSnapshotDownload(
		std::shared_ptr<DocumentDownloadState> state,
		not_null<DocumentData*> document) {
	if (state->finished || document->loading()) {
		return;
	}
	state->finished = true;
	state->lifetime.destroy();

	auto source = QString();
	if (FileHasExactSize(state->tempPath, state->expectedSize)) {
		source = state->tempPath;
	} else {
		const auto loaded = document->filepath(true);
		if (FileHasExactSize(loaded, state->expectedSize)) {
			source = loaded;
		}
	}
	auto ready = FileHasExactSize(state->destPath, state->expectedSize);
	if (!source.isEmpty() && !ready) {
		QFile::remove(state->destPath);
		if (QFile::copy(source, state->destPath)) {
			ready = FileHasExactSize(state->destPath, state->expectedSize);
		} else {
			QFile::remove(state->destPath);
		}
	}
	if (!state->tempPath.isEmpty() && state->tempPath != state->destPath) {
		QFile::remove(state->tempPath);
	}
	if (!ready) {
		return;
	}
	const auto documentType = static_cast<int>(AyuMediaKind::DocumentFile);
	AyuDatabase::updateEditedMessageMediaByIdentity(
		state->userId,
		state->dialogId,
		state->messageId,
		state->entityCreateDate,
		state->destPath.toStdString(),
		documentType,
		state->mimeType,
		state->attributesSerialized);
	AyuDatabase::updateDeletedMessageMediaByIdentity(
		state->userId,
		state->dialogId,
		state->messageId,
		state->entityCreateDate,
		state->destPath.toStdString(),
		documentType,
		state->mimeType,
		state->attributesSerialized);
}

void StartDocumentSnapshotDownload(const PendingSnapshotDownload &pending) {
	auto state = std::make_shared<DocumentDownloadState>();
	state->weakSession = base::make_weak(pending.session);
	state->documentId = pending.document->id;
	state->expectedSize = pending.expectedSize;
	state->tempPath = pending.tempPath;
	state->destPath = pending.destPath;
	state->userId = pending.userId;
	state->dialogId = pending.dialogId;
	state->messageId = pending.messageId;
	state->entityCreateDate = pending.entityCreateDate;
	state->mimeType = pending.mimeType;
	state->attributesSerialized = pending.attributesSerialized;

	const auto document = not_null<DocumentData*>(pending.document);
	if (!document->loading()) {
		// Explicit-download path used by the document view; a loader that
		// is already running (e.g. a user download) is left untouched and
		// its result is picked up via filepath() on completion instead.
		document->save(pending.origin, state->tempPath);
	}
	if (!document->loading()) {
		CompleteDocumentSnapshotDownload(state, document);
		return;
	}
	pending.session->data().documentLoadProgress(
	) | rpl::filter([documentId = state->documentId](
			not_null<DocumentData*> changed) {
		return changed->id == documentId && !changed->loading();
	}) | rpl::on_next([state](not_null<DocumentData*> changed) {
		if (!state->weakSession.get()) {
			const auto keepAlive = state;
			state->lifetime.destroy();
			return;
		}
		CompleteDocumentSnapshotDownload(state, changed);
	}, state->lifetime);
}

struct PhotoDownloadState {
	base::weak_ptr<Main::Session> weakSession;
	std::shared_ptr<Data::PhotoMedia> view;
	PhotoId photoId = 0;
	ID userId = 0;
	ID dialogId = 0;
	int messageId = 0;
	int entityCreateDate = 0;
	rpl::lifetime lifetime;
	bool finished = false;
};

void CompletePhotoSnapshotDownload(
		std::shared_ptr<PhotoDownloadState> state) {
	if (state->finished) {
		return;
	}
	const auto *session = state->weakSession.get();
	const auto view = state->view;
	if (!session || !view || !view->loaded()) {
		return;
	}
	state->finished = true;
	state->lifetime.destroy();

	const auto photo = session->data().photo(state->photoId);
	const auto large = Data::PhotoSize::Large;
	const auto isVideo = photo->hasVideo()
		&& !view->videoContent(large).isEmpty();
	const auto bytes = isVideo
		? view->videoContent(large)
		: view->imageBytes(large);
	if (!bytes.isEmpty() && bytes.size() > kMaxSnapshotFileSize) {
		return;
	}
	auto identity = AyuMessageBase();
	identity.userId = state->userId;
	identity.dialogId = state->dialogId;
	identity.messageId = state->messageId;
	identity.entityCreateDate = state->entityCreateDate;
	const auto dest = SnapshotPath(
		identity,
		static_cast<uint64>(photo->id),
		isVideo ? u"mp4"_q : u"jpg"_q);
	if (!view->saveToFile(dest)) {
		return;
	}
	const auto documentType = static_cast<int>(AyuMediaKind::Photo);
	AyuDatabase::updateEditedMessageMediaByIdentity(
		state->userId,
		state->dialogId,
		state->messageId,
		state->entityCreateDate,
		dest.toStdString(),
		documentType,
		std::string(),
		std::vector<char>());
	AyuDatabase::updateDeletedMessageMediaByIdentity(
		state->userId,
		state->dialogId,
		state->messageId,
		state->entityCreateDate,
		dest.toStdString(),
		documentType,
		std::string(),
		std::vector<char>());
}

void StartPhotoSnapshotDownload(const PendingSnapshotDownload &pending) {
	const auto photo = not_null<PhotoData*>(pending.photo);
	const auto view = photo->createMediaView();
	if (!view) {
		return;
	}
	view->wanted(Data::PhotoSize::Large, pending.origin);
	if (photo->hasVideo()) {
		view->videoWanted(Data::PhotoSize::Large, pending.origin);
	}

	auto state = std::make_shared<PhotoDownloadState>();
	state->weakSession = base::make_weak(pending.session);
	state->view = view;
	state->photoId = photo->id;
	state->userId = pending.userId;
	state->dialogId = pending.dialogId;
	state->messageId = pending.messageId;
	state->entityCreateDate = pending.entityCreateDate;

	if (view->loaded()) {
		CompletePhotoSnapshotDownload(state);
		return;
	}
	const auto *session = pending.session;
	session->downloaderTaskFinished(
	) | rpl::filter([state] {
		return state->weakSession.get() && state->view->loaded();
	}) | rpl::on_next([state] {
		CompletePhotoSnapshotDownload(state);
	}, state->lifetime);
	session->data().photoLoadProgress(
	) | rpl::filter([state](not_null<PhotoData*> changed) {
		return changed->id == state->photoId;
	}) | rpl::on_next([state] {
		if (state->finished) {
			return;
		}
		if (!state->weakSession.get()) {
			const auto keepAlive = state;
			state->finished = true;
			state->lifetime.destroy();
			return;
		}
		if (state->view->loaded()) {
			CompletePhotoSnapshotDownload(state);
			return;
		}
		const auto *session = state->weakSession.get();
		if (!session->data().photo(state->photoId)->loading()) {
			const auto keepAlive = state;
			state->finished = true;
			state->lifetime.destroy();
		}
	}, state->lifetime);
}

void StartPendingSnapshotDownload(
		std::optional<PendingSnapshotDownload> &&pending) {
	if (!pending.has_value()) {
		return;
	}
	if (pending->kind == PendingSnapshotDownload::Kind::Document) {
		StartDocumentSnapshotDownload(*pending);
	} else {
		StartPhotoSnapshotDownload(*pending);
	}
}

void FillMediaSnapshot(
		not_null<HistoryItem*> item,
		AyuMessageBase &message,
		std::optional<PendingSnapshotDownload> *pending) {
	message.mediaPath.clear();
	message.hqThumbPath.clear();
	message.documentType = static_cast<int>(AyuMediaKind::None);
	message.mimeType.clear();
	message.documentAttributesSerialized.clear();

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
			if (pending) {
				*pending = PendingSnapshotDownload{
					.kind = PendingSnapshotDownload::Kind::Photo,
					.session = &item->history()->owner().session(),
					.photo = photo,
					.userId = message.userId,
					.dialogId = message.dialogId,
					.messageId = message.messageId,
					.entityCreateDate = message.entityCreateDate,
					.origin = item->fullId(),
					.destPath = dest,
				};
			}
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
	message.documentAttributesSerialized =
		AyuMapper::serializeDocumentAttributes(doc);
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

	auto thumbDest = QString();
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
				thumbDest = dest;
			}
		}
	}

	const auto isVideo = doc->isVideoFile()
		|| QString::fromStdString(mime).startsWith(
			u"video/"_q,
			Qt::CaseInsensitive);
	if (pending
		&& isVideo
		&& doc->size > 0
		&& doc->size <= kMaxSnapshotFileSize) {
		// Streamed-only video: keep a provisional row now and download
		// the old file in the background; the completion handler fills
		// in mediaPath once the file lands in the snapshot directory.
		message.mediaPath.clear();
		message.documentType = static_cast<int>(AyuMediaKind::DocumentFile);
		message.mimeType = mime;
		message.hqThumbPath = thumbDest.toStdString();
		const auto dest = SnapshotPath(message, doc->id, ext);
		*pending = PendingSnapshotDownload{
			.kind = PendingSnapshotDownload::Kind::Document,
			.session = &item->history()->owner().session(),
			.document = doc,
			.userId = message.userId,
			.dialogId = message.dialogId,
			.messageId = message.messageId,
			.entityCreateDate = message.entityCreateDate,
			.origin = item->fullId(),
			.destPath = dest,
			.tempPath = dest + u".download"_q,
			.expectedSize = doc->size,
			.mimeType = mime,
			.attributesSerialized = message.documentAttributesSerialized,
		};
		return;
	}
	if (!thumbDest.isEmpty()) {
		setFile(thumbDest, AyuMediaKind::DocThumb);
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

[[nodiscard]] std::optional<PendingSnapshotDownload> map(
		not_null<HistoryItem*> item,
		AyuMessageBase &message) {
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

	auto pending = std::optional<PendingSnapshotDownload>();
	FillMediaSnapshot(item, message, &pending);
	// message.documentSerialized
	// message.thumbsSerialized
	return pending;
}

void addEditedMessage(not_null<HistoryItem *> item) {
	EditedMessage message;
	auto pending = map(item, message);

	if (message.text.empty()
		&& message.documentType == static_cast<int>(AyuMediaKind::None)) {
		return;
	}

	AyuDatabase::addEditedMessage(message);
	StartPendingSnapshotDownload(std::move(pending));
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
	auto pending = map(item, message);

	if (message.text.empty()
		&& message.documentType == static_cast<int>(AyuMediaKind::None)) {
		return;
	}

	AyuDatabase::addDeletedMessage(message);
	StartPendingSnapshotDownload(std::move(pending));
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
