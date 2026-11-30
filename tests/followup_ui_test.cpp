#include "application.h"
#include "tags.h"
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtTest>
#include <QElapsedTimer>
#include <memory>
#include <sys/stat.h>

namespace {
// Popup and view delegates are not necessarily QObject children of Main.qml.
QQuickItem *findVisual(QQuickItem *parent, const QString &name) {
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    for (auto *child : parent->childItems())
        if (auto *match = findVisual(child, name))
            return match;
    return nullptr;
}

QList<QQuickItem *> visualItems(QQuickItem *parent, const QString &name) {
    QList<QQuickItem *> result;
    if (!parent)
        return result;
    if (parent->objectName() == name)
        result.append(parent);
    for (auto *child : parent->childItems())
        result.append(visualItems(child, name));
    return result;
}

QStringList placeUris(const QVariantList &places, bool disk) {
    QStringList result;
    for (const auto &place : places) {
        const auto entry = place.toMap();
        if (entry.value("disk").toBool() == disk)
            result.append(entry.value("uri").toString());
    }
    return result;
}

int fileMode(const QString &path) {
    struct stat info{};
    return ::stat(QFile::encodeName(path).constData(), &info) == 0 ? int(info.st_mode & 0777) : -1;
}
} // namespace

class FollowupUiTest : public QObject {
    Q_OBJECT
  private:
    // Declared in lifetime order: QML is destroyed before its controller and fixtures.
    std::unique_ptr<QTemporaryDir> fixture;
    std::unique_ptr<AppSettings> settings;
    std::unique_ptr<SearchIndex> search;
    std::unique_ptr<Operations> operations;
    std::unique_ptr<Application> controller;
    std::unique_ptr<QQmlEngine> engine;
    std::unique_ptr<QObject> root;
    QQuickWindow *window = nullptr;
    QQuickItem *left = nullptr;

    QQuickItem *item(const QString &name) const {
        return findVisual(window->contentItem(), name);
    }
    QObject *object(const char *name) const {
        return root->findChild<QObject *>(name);
    }
    QString uri(const QString &name) const {
        return nook::normalizeUri(fixture->path() + "/" + name);
    }
    QQuickItem *entry(const QString &fileUri) const {
        for (auto *row : visualItems(left, "fileEntry"))
            if (row->property("fileUri").toString() == fileUri && row->isVisible())
                return row;
        return nullptr;
    }
    void click(QQuickItem *target, Qt::MouseButton button = Qt::LeftButton) {
        QVERIFY(target);
        QVERIFY(target->isVisible());
        QVERIFY(target->isEnabled());
        const auto point = target->mapToScene({target->width() / 2, target->height() / 2});
        QVERIFY2(window->contentItem()->boundingRect().contains(point), "Click must be inside the scene");
        QTest::mouseClick(window, button, Qt::NoModifier, point.toPoint());
    }
    void revealSetting(QQuickItem *target) {
        QVERIFY(target);
        auto *scroll = item("settingsScroll");
        QVERIFY(scroll);
        auto *page = scroll->property("contentItem").value<QQuickItem *>();
        QVERIFY(page);
        const auto offset = target->mapToItem(page, {0, 0}).y();
        page->setProperty("contentY", qBound(0.0, page->property("contentY").toReal() + offset - 30,
                                            qMax(0.0, page->property("contentHeight").toReal() - page->height())));
        QTest::qWait(100);
    }
    void blankContext() {
        auto *area = item("emptyAreaPointer");
        QVERIFY(area);
        // Below both fixture rows, away from scroll bars and the pane footer.
        QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier,
                          area->mapToScene({area->width() - 40, area->height() - 40}).toPoint());
        auto *menu = object("blankContextMenu");
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        // opened is synchronous with disabled animations; popup layout and edge
        // clamping still need a render/polish pass before pointer hit testing.
        QTest::qWait(100);
    }
    void closeSettings() {
        auto *panel = object("settingsDialog");
        QVERIFY(panel);
        auto *header = panel->property("header").value<QQuickItem *>();
        QVERIFY(header);
        QQuickItem *close = nullptr;
        for (auto *child : header->childItems())
            if (child->property("hint").toString() == QStringLiteral("关闭设置"))
                close = child;
        QVERIFY(close);
        click(close);
        QTRY_VERIFY(!panel->property("visible").toBool());
    }
    void checkPopupBounds(QObject *popup) {
        QVERIFY(popup);
        auto *content = popup->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        auto *frame = content->parentItem();
        QVERIFY(frame);
        const auto rect = frame->mapRectToScene(frame->boundingRect());
        QVERIFY2(rect.left() >= -1 && rect.top() >= -1 && rect.right() <= window->width() + 1 &&
                     rect.bottom() <= window->height() + 1,
                 qPrintable(QString("Popup outside %1x%2 scene: %3,%4 %5x%6")
                                .arg(window->width())
                                .arg(window->height())
                                .arg(rect.x())
                                .arg(rect.y())
                                .arg(rect.width())
                                .arg(rect.height())));
    }

    // Stand-in for a file drag. The platform drag cannot be driven offscreen, but Qt Quick's
    // internal drags reach the same DropAreas; the source names the uris (see dragUris).
    QQuickItem *dragProbe(const QStringList &uris) {
        QQmlComponent component(engine.get());
        component.setData("import QtQuick\nItem { property var fileUris: []; width: 1; height: 1;"
                          " Drag.dragType: Drag.Internal; function begin() { Drag.active = true }"
                          " function release() { return Drag.drop() } function abandon() { Drag.cancel() } }",
                          QUrl());
        auto *probe = qobject_cast<QQuickItem *>(component.create());
        if (!probe)
            return nullptr;
        probe->setParent(root.get());
        probe->setParentItem(window->contentItem());
        probe->setProperty("fileUris", uris);
        QMetaObject::invokeMethod(probe, "begin");
        return probe;
    }
    void hoverAt(QQuickItem *probe, QQuickItem *target, QPointF offset = {}) {
        QVERIFY(probe && target);
        probe->setPosition(target->mapToScene(QPointF(target->width() / 2, target->height() / 2) + offset));
    }
    QQuickItem *crumb(const QString &title) const {
        for (auto *button : visualItems(window->contentItem(), "crumbButton"))
            if (button->property("text").toString() == title && button->isVisible())
                return button;
        return nullptr;
    }

  private Q_SLOTS:
    void init() {
        fixture = std::make_unique<QTemporaryDir>(QString(NOOK_BINARY_DIR) + "/followup-fixture-XXXXXX");
        QVERIFY(fixture->isValid());
        QFile sample(fixture->path() + "/sample.txt");
        QVERIFY(sample.open(QIODevice::WriteOnly));
        QCOMPARE(sample.write("Followup preview fixture\n"), qint64(25));
        sample.close();
        QVERIFY(QDir().mkdir(fixture->path() + "/folder"));
        settings = std::make_unique<AppSettings>();
        settings->store().clear();
        settings->set("startFolder", fixture->path());
        settings->set("roots", QStringList{fixture->path()});
        settings->set("theme", "dark");
        settings->set("animations", false);
        settings->set("hoverPreview", false);
        settings->set("uiScale", 1.0);
        settings->set("quickAccess", QStringList{});
        settings->set("quickAccessOrder", QStringList{});
        search = std::make_unique<SearchIndex>();
        operations = std::make_unique<Operations>();
        controller = std::make_unique<Application>(search.get(), operations.get(), settings.get(), false);
        controller->preview()->setWorkerExecutable(QCoreApplication::applicationDirPath() + "/nook");
        controller->glance()->setWorkerExecutable(QCoreApplication::applicationDirPath() + "/nook");
        engine = std::make_unique<QQmlEngine>();
        engine->addImageProvider("thumb", new ThumbnailProvider);
        QQmlComponent component(engine.get(),
                                QUrl::fromLocalFile(QString(NOOK_SOURCE_DIR) + "/qml/Main.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        root.reset(
            component.createWithInitialProperties({{"controller", QVariant::fromValue(controller.get())}}));
        QVERIFY2(root, qPrintable(component.errorString()));
        window = qobject_cast<QQuickWindow *>(root.get());
        // The test window is larger than the offscreen screen, which would count as filling it
        // (as a maximized window does) and bring up the details pane; detailsPane() turns it on.
        root->setProperty("roomy", false);
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        QTRY_VERIFY(!controller->left()->loading());
        QCOMPARE(controller->left()->count(), 2);
        left = item("leftPane");
        QVERIFY(left);
        QTRY_VERIFY(left->height() > 400);
        QTRY_VERIFY(entry(uri("sample.txt")));
    }

    void cleanup() {
        if (window)
            window->close();
        root.reset();
        window = nullptr;
        left = nullptr;
        engine.reset();
        controller.reset();
        operations.reset();
        search.reset();
        settings.reset();
        QThreadPool::globalInstance()->waitForDone();
        fixture.reset();
    }

    void collapsibleGroupingToolbarAndList() {
        auto *button = item("groupingButton");
        auto *hidden = item("hiddenFilesButton");
        QVERIFY(button && hidden);
        QCOMPARE(hidden->property("text").toString(), QString());
        auto *groups = controller->left()->groups();
        QCOMPARE(groups->mode(), QString("none"));
        click(button);
        auto *menu = object("groupingMenu");
        QVERIFY(menu); QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(item("groupType"));
        click(item("groupType"));
        QCOMPARE(groups->mode(), QString("type"));
        QTRY_VERIFY(left->property("grouped").toBool());
        QTRY_VERIFY(entry(uri("sample.txt")));
        auto header = [&](const QString &key) -> QQuickItem * {
            for (auto *heading : visualItems(left, "fileGroupHeader"))
                if (heading->isVisible() && heading->property("groupKey").toString() == key) return heading;
            return nullptr;
        };
        QTRY_VERIFY(header("04-documents"));
        auto *documents = header("04-documents");
        auto *select = findVisual(documents, "selectFileGroupButton");
        click(select); QCOMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        QTRY_COMPARE(documents->property("picked").toInt(), 1);
        const auto at = documents->mapToScene({60, documents->height()/2}).toPoint();
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(!entry(uri("sample.txt")));
        QCOMPARE(controller->left()->selectedCount(), 1);
        QTRY_VERIFY(header("04-documents")->property("collapsed").toBool());
        QVERIFY(!object("nameDialog")->property("visible").toBool());
        click(header("04-documents"));
        QTRY_VERIFY(entry(uri("sample.txt")));
        // Header hit-testing must never translate its layout index into a real file row.
        auto *area = item("emptyAreaPointer");
        auto *view = item("groupedFileList");
        QVERIFY(area && view);
        documents = header("04-documents");
        QVERIFY(documents);
        const auto inView = documents->mapToItem(view, {50, documents->height()/2});
        QVariant hit;
        QVERIFY(QMetaObject::invokeMethod(left, "sourceAt", Q_RETURN_ARG(QVariant, hit),
                Q_ARG(QVariant, QVariant::fromValue(view)), Q_ARG(QVariant, inView.x()),
                Q_ARG(QVariant, inView.y() + view->property("contentY").toReal())));
        QCOMPARE(hit.toInt(), -1);
        QVariant blankRows;
        const double bottom = view->property("contentY").toReal() + view->height();
        QVERIFY(QMetaObject::invokeMethod(left, "rowsIn", Q_RETURN_ARG(QVariant, blankRows),
            Q_ARG(QVariant, 20), Q_ARG(QVariant, bottom-30), Q_ARG(QVariant, 300), Q_ARG(QVariant, bottom-10)));
        const auto blank = blankRows.canConvert<QJSValue>() ? blankRows.value<QJSValue>().toVariant().toList() : blankRows.toList();
        QVERIFY(blank.isEmpty()); // a band entirely below the last row must not select that row
        auto *probe = dragProbe({uri("sample.txt")});
        QVERIFY(probe);
        hoverAt(probe, header("00-folders")); QTest::qWait(100);
        QCOMPARE(left->property("dropRow").toInt(), -1);
        hoverAt(probe, entry(uri("folder"))); QTest::qWait(100);
        QVERIFY(left->property("dropRow").toInt() >= 0);
        groups->collapseAll(); QTest::qWait(100);
        QCOMPARE(left->property("dropRow").toInt(), -1);
        QMetaObject::invokeMethod(probe, "abandon"); probe->deleteLater();
        groups->expandAll(); QTRY_VERIFY(entry(uri("sample.txt")));
        window->resize(920, 640); QTest::qWait(100);
        QVERIFY(button->mapRectToScene(button->boundingRect()).right() <= 920);
        QVERIFY(item("toolbarTerminalButton")->mapRectToScene(item("toolbarTerminalButton")->boundingRect()).right() <= 920);
        window->resize(1280, 820); QTest::qWait(100);
        QVERIFY(window->grabWindow().save("/tmp/nook-grouping-list.png"));
        left->setProperty("searchMode", true); QTRY_VERIFY(!left->property("grouped").toBool());
        left->setProperty("searchMode", false); QTRY_VERIFY(left->property("grouped").toBool());
    }

    void groupingGridResizeSelectionAndKeyboard() {
        left->setProperty("thumbnails", false);
        for (const auto &name : {"a.png", "b.txt", "c.txt", "d.mp3"}) {
            QFile file(fixture->path() + "/" + name);
            QVERIFY(file.open(QIODevice::WriteOnly)); file.write("fixture");
        }
        controller->left()->refresh();
        QTRY_VERIFY(!controller->left()->loading()); QTRY_COMPARE(controller->left()->count(), 6);
        auto *groups = controller->left()->groups(); groups->setMode("type");
        controller->setGrid(true);
        QTRY_VERIFY(left->property("grouped").toBool());
        QTRY_VERIFY(entry(uri("a.png"))); QTRY_VERIFY(entry(uri("d.mp3")));
        auto *view = item("groupedFileList"); QVERIFY(view);
        QVERIFY(groups->columns() > 1);
        const auto imageRect = entry(uri("a.png"))->mapRectToScene(entry(uri("a.png"))->boundingRect());
        const auto audioRect = entry(uri("d.mp3"))->mapRectToScene(entry(uri("d.mp3"))->boundingRect());
        QVERIFY(audioRect.top() > imageRect.bottom()); // every heading spans the complete grid row
        click(entry(uri("a.png")));
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{uri("d.mp3")});
        QTest::keyClick(window, Qt::Key_Down, Qt::ShiftModifier);
        QTRY_COMPARE(controller->left()->selectedCount(), 2);
        QTest::keyClick(window, Qt::Key_End);
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        auto *last = entry(uri("sample.txt")); QTRY_VERIFY(last);
        const auto local = last->mapToItem(view, {last->width()/2, last->height()/2});
        QVariant rows;
        QVERIFY(QMetaObject::invokeMethod(left, "rowsIn", Q_RETURN_ARG(QVariant, rows),
                Q_ARG(QVariant, local.x()-1), Q_ARG(QVariant, local.y()+view->property("contentY").toReal()-1),
                Q_ARG(QVariant, local.x()+1), Q_ARG(QVariant, local.y()+view->property("contentY").toReal()+1)));
        const auto pickedRows = rows.canConvert<QJSValue>() ? rows.value<QJSValue>().toVariant().toList() : rows.toList();
        QCOMPARE(pickedRows.size(), 1);
        QCOMPARE(controller->left()->entry(pickedRows.first().toInt())["fileUri"].toString(), uri("sample.txt"));
        const int oldColumns = groups->columns();
        window->resize(920, 640); QTest::qWait(120);
        QVERIFY(groups->columns() <= oldColumns);
        groups->collapseAll(); QTest::qWait(80);
        QCOMPARE(controller->left()->selectedCount(), 1);
        QVERIFY(!entry(uri("sample.txt")));
        groups->expandAll();
        QMetaObject::invokeMethod(view, "forceLayout");
        QMetaObject::invokeMethod(left, "revealRow", Q_ARG(QVariant, groups->sourceForUri(uri("sample.txt"))));
        QTRY_VERIFY(entry(uri("sample.txt")));
        window->resize(1280, 820); QTest::qWait(100);
        QVERIFY(window->grabWindow().save("/tmp/nook-grouping-grid.png"));
        controller->setGrid(false); QTRY_VERIFY(entry(uri("sample.txt")));
        QCOMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
    }

    void groupingLongScrollHitsAndRefreshAnchor() {
        left->setProperty("thumbnails", false);
        QList<nook::Entry> files;
        for (int i = 0; i < 900; ++i) {
            nook::Entry file;
            file.name = QString("%1.%2").arg(i, 4, 10, QLatin1Char('0')).arg(i < 300 ? "png" : "txt");
            file.uri = uri(file.name); file.size = i; file.icon = nook::iconFor(file.name, false);
            files.append(file);
        }
        auto *model = controller->left();
        model->replaceEntries(files);
        auto *groups = model->groups(); groups->setMode("type");
        auto *view = item("groupedFileList"); QVERIFY(view);
        for (bool grid : {false, true}) {
            controller->setGrid(grid); QTest::qWait(80);
            for (int at : {50, 290, 650}) {
                QMetaObject::invokeMethod(left, "revealRow", Q_ARG(QVariant, at));
                QTest::qWait(100);
                int checked = 0;
                for (auto *file : visualItems(left, "fileEntry")) {
                    if (!file->isVisible()) continue;
                    const auto point = file->mapToItem(view, {file->width()/2, file->height()/2});
                    if (point.y() < 5 || point.y() > view->height()-5) continue;
                    const double x = point.x() + view->property("contentX").toReal();
                    const double y = point.y() + view->property("contentY").toReal();
                    QVariant rows;
                    QVERIFY(QMetaObject::invokeMethod(left, "rowsIn", Q_RETURN_ARG(QVariant, rows),
                        Q_ARG(QVariant, x-1), Q_ARG(QVariant, y-1), Q_ARG(QVariant, x+1), Q_ARG(QVariant, y+1)));
                    const auto picked = rows.canConvert<QJSValue>() ? rows.value<QJSValue>().toVariant().toList() : rows.toList();
                    QCOMPARE(picked.size(), 1);
                    QCOMPARE(model->entry(picked.first().toInt())["fileUri"].toString(), file->property("fileUri").toString());
                    ++checked;
                }
                QVERIFY(checked > 0);
            }
        }
        controller->setGrid(false); QTest::qWait(80);
        QMetaObject::invokeMethod(left, "revealRow", Q_ARG(QVariant, 650)); QTest::qWait(100);
        QVariant captured;
        QVERIFY(QMetaObject::invokeMethod(left, "captureGroupViewport", Q_RETURN_ARG(QVariant, captured)));
        const auto anchor = captured.canConvert<QJSValue>() ? captured.value<QJSValue>().toVariant().toMap() : captured.toMap();
        const QString anchorUri = anchor.value("uri").toString();
        QVERIFY(!anchorUri.isEmpty());
        const double offset = anchor.value("offset").toDouble();
        const double bandX = view->width()-90;
        const double scrollY = view->property("contentY").toReal();
        QVariant expectedRows;
        QVERIFY(QMetaObject::invokeMethod(left, "rowsIn", Q_RETURN_ARG(QVariant, expectedRows),
            Q_ARG(QVariant, bandX), Q_ARG(QVariant, scrollY+60), Q_ARG(QVariant, bandX+20), Q_ARG(QVariant, scrollY+165)));
        const auto bandRows = expectedRows.canConvert<QJSValue>() ? expectedRows.value<QJSValue>().toVariant().toList() : expectedRows.toList();
        QStringList expectedUris;
        for (const auto &row : bandRows) expectedUris.append(model->entry(row.toInt())["fileUri"].toString());
        QVERIFY(!expectedUris.isEmpty());
        const auto from = view->mapToScene({bandX, 60}).toPoint();
        const auto to = view->mapToScene({bandX+20, 165}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
        for (int step = 1; step <= 8; ++step) QTest::mouseMove(window, from+(to-from)*step/8);
        QTRY_VERIFY(item("selectionBand")->isVisible());
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to);
        QTRY_COMPARE(model->selectedUris(), expectedUris);
        std::reverse(files.begin(), files.end());
        model->replaceEntries(files);
        QTRY_VERIFY(groups->ready()); QTest::qWait(150);
        QTRY_VERIFY(entry(anchorUri));
        QVERIFY2(qAbs(entry(anchorUri)->mapToItem(view, {0, 0}).y() - offset) < 2,
                 "Refresh/reorder must preserve the top file and its pixel offset");
        const auto now = groups->sourceForUri(anchorUri);
        groups->selectSource(now, 0);
        left->setProperty("currentRow", now);
        model->clearSelection();
        QVariant active;
        QVERIFY(QMetaObject::invokeMethod(left, "currentEntry", Q_RETURN_ARG(QVariant, active)));
        const auto current = active.canConvert<QJSValue>() ? active.value<QJSValue>().toVariant().toMap() : active.toMap();
        QVERIFY(current.value("fileUri").toString().isEmpty());
        groups->selectGroup("01-images");
        QVERIFY(QMetaObject::invokeMethod(left, "currentEntry", Q_RETURN_ARG(QVariant, active)));
        const auto selected = active.canConvert<QJSValue>() ? active.value<QJSValue>().toVariant().toMap() : active.toMap();
        QVERIFY(model->selectedUris().contains(selected.value("fileUri").toString()));
    }

    void undoHistoryAndTaskCard() {
        auto *card = item("recentActivity");
        QVERIFY(card && !card->isVisible());
        QVERIFY(!item("undoHistoryHint")->isVisible());
        controller->navigate(uri("folder"));
        QTRY_VERIFY(!controller->left()->loading());
        QVERIFY(operations->undoHistory().isEmpty());
        QVERIFY(!card->isVisible());
        controller->navigate(uri(""));
        QTRY_VERIFY(!controller->left()->loading());
        operations->run("copy", {uri("sample.txt")}, uri("folder"));
        QTRY_VERIFY(!operations->busy());
        QTRY_COMPARE(visualItems(window->contentItem(), "undoHistoryRow").size(), 1);
        QTRY_VERIFY(card->isVisible());
        blankContext();
        auto *undo = object("undoFileOperationMenuItem");
        QVERIFY(undo && undo->property("enabled").toBool());
        QVERIFY(undo->property("text").toString().contains(QStringLiteral("撤销粘贴")));
        click(qobject_cast<QQuickItem *>(undo));
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(!QFile::exists(fixture->path() + "/folder/sample.txt"));
        QVERIFY(QFile::exists(fixture->path() + "/sample.txt"));
        QTRY_COMPARE(visualItems(window->contentItem(), "undoHistoryRow").size(), 0);
        QTRY_VERIFY(!card->isVisible());

        QVERIFY(QFile::copy(fixture->path() + "/sample.txt", fixture->path() + "/folder/sample.txt"));
        operations->run("copy", {uri("sample.txt")}, uri("folder"));
        QTRY_VERIFY(operations->waitingConflict());
        QTRY_VERIFY(card->property("taskActive").toBool());
        QTRY_VERIFY(card->isVisible());
        QTRY_VERIFY(item("sidebarTaskProgress")->isVisible());
        auto *conflict = object("conflictDialog");
        QVERIFY(QMetaObject::invokeMethod(conflict, "close"));
        QTest::qWait(100);
        click(item("sidebarCancelTaskButton"));
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(!card->property("taskActive").toBool());
        QTRY_VERIFY(!card->isVisible());
        operations->run("touch", {}, uri(""), "new.txt");
        QTRY_VERIFY(!operations->busy());
        QTRY_COMPARE(visualItems(window->contentItem(), "undoHistoryRow").size(), 1);
        QTRY_VERIFY(card->isVisible());
        auto *row = visualItems(window->contentItem(), "undoHistoryRow").first();
        click(row);
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(!QFile::exists(fixture->path() + "/new.txt"));
        QTRY_VERIFY(!card->isVisible());
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-undo-history.png"));
    }

    void undoHistoryAllowsSelectingAnyRow() {
        for (int i = 0; i < 3; ++i) {
            operations->run("touch", {}, uri(""), "selective-" + QString::number(i));
            QTRY_VERIFY(!operations->busy());
        }
        QTRY_COMPARE(visualItems(window->contentItem(), "undoHistoryRow").size(), 3);
        QTRY_VERIFY(item("undoHistoryHint")->property("text").toString().contains(QStringLiteral("任意")));
        auto expected = operations->undoHistory();
        for (int index : {1, 1, 0}) {
            QQuickItem *selected = nullptr;
            for (auto *row : visualItems(window->contentItem(), "undoHistoryRow")) {
                QVERIFY(row->isEnabled());
                if (row->property("index").toInt() == index)
                    selected = row;
            }
            QVERIFY(selected);
            const auto name = selected->property("modelData").toMap().value("detail").toString();
            QCOMPARE(selected->property("modelData"), expected.at(index));
            expected.removeAt(index);
            QTest::qWait(100);
            click(selected);
            QTRY_VERIFY(!operations->busy());
            QVERIFY2(operations->errors().isEmpty(), qPrintable(operations->errors().join("\n")));
            QVERIFY(!QFile::exists(name));
            QCOMPARE(operations->undoHistory(), expected);
            for (const auto &record : expected)
                QVERIFY(QFile::exists(record.toMap().value("detail").toString()));
        }
        QVERIFY(operations->undoHistory().isEmpty());
        QTRY_VERIFY(!item("recentActivity")->isVisible());
    }

    void undoHistoryAtSmallWindowAndHighScale() {
        for (int i = 0; i < 5; ++i) {
            operations->run("touch", {}, uri(""), "undo-long-file-name-" + QString::number(i) + ".txt");
            QTRY_VERIFY(!operations->busy());
        }
        settings->set("uiScale", 1.5);
        window->resize(920, 640);
        QTest::qWait(150);
        auto *card = item("recentActivity");
        auto *sidebar = item("sidebar");
        auto *scroll = item("undoHistoryScroll");
        QVERIFY(card && sidebar && scroll);
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-undo-small.png"));
        QVERIFY2(sidebar->height() >= 80, qPrintable(QString::number(sidebar->height())));
        QVERIFY(card->height() <= 145);
        QVERIFY(scroll->property("clip").toBool());
        auto *page = scroll->property("contentItem").value<QQuickItem *>();
        QVERIFY(page);
        QVERIFY(page->property("contentHeight").toReal() > page->height());
        page->setProperty("contentY", page->property("contentHeight").toReal() - page->height());
        QTest::qWait(100);
        QQuickItem *last = nullptr;
        for (auto *row : visualItems(window->contentItem(), "undoHistoryRow"))
            if (row->property("index").toInt() == 4) last = row;
        QVERIFY(last && last->isEnabled());
        const auto center = last->mapToItem(scroll, {last->width() / 2, last->height() / 2});
        QVERIFY(scroll->boundingRect().contains(center));
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-undo-small.png"));
        click(last);
        QTRY_VERIFY(!operations->busy());
        QVERIFY2(operations->errors().isEmpty(), qPrintable(operations->errors().join("\n")));
        QCOMPARE(operations->undoHistory().size(), 4);
        QVERIFY(!QFile::exists(fixture->path() + "/undo-long-file-name-0.txt"));
        QVERIFY(QFile::exists(fixture->path() + "/undo-long-file-name-4.txt"));
        QTest::qWait(100);
        click(item("clearUndoHistoryButton"));
        QVERIFY(operations->undoHistory().isEmpty());
        QTRY_VERIFY(!card->isVisible());
        QVERIFY(QFile::exists(fixture->path() + "/undo-long-file-name-4.txt"));
    }

    void undoShortcutRespectsTextEditing() {
        operations->run("touch", {}, uri(""), "shortcut.txt");
        QTRY_VERIFY(!operations->busy());
        auto *address = item("addressField");
        if (!address) {
            QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        } else {
            address->forceActiveFocus();
        }
        QTRY_VERIFY(root->property("editingText").toBool());
        QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier);
        QTest::qWait(100);
        QVERIFY(QFile::exists(fixture->path() + "/shortcut.txt"));
        QTest::keyClick(window, Qt::Key_Escape);
        click(entry(uri("sample.txt")));
        QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(!QFile::exists(fixture->path() + "/shortcut.txt"));
    }
    void taskErrorsVisibleBeforeCompletion() {
        QVERIFY(QFile::copy(fixture->path() + "/sample.txt", fixture->path() + "/folder/sample.txt"));
        operations->run("copy", {uri("missing"), uri("sample.txt")}, uri("folder"));
        QTRY_VERIFY(operations->waitingConflict());
        QVERIFY(operations->busy());
        QCOMPARE(operations->errors().size(), 1);
        QTRY_VERIFY(item("sidebarTaskErrorsButton")->isVisible());
        auto *conflict = object("conflictDialog");
        QVERIFY(QMetaObject::invokeMethod(conflict, "close"));
        QTest::qWait(100);
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-task-progress.png"));
        click(item("sidebarTaskErrorsButton"));
        auto *errors = object("errorsDialog");
        QVERIFY(errors);
        QTRY_VERIFY(errors->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(errors, "close"));
        operations->cancel();
        QTRY_VERIFY(!operations->busy());
    }
    void indexInformationLivesInSettings() {
        click(item("settingsButton"));
        auto *panel = object("settingsDialog");
        QTRY_VERIFY(panel->property("opened").toBool());
        click(item("settingsCategory2"));
        QTest::qWait(100);
        auto *count = item("indexedCountLabel");
        QVERIFY(count);
        QVERIFY(count->isVisible());
        QCOMPARE(count->property("text").toString(), QLocale().toString(controller->search()->indexed()) + QStringLiteral(" 个项目"));
        // QML's default general format switches to exponent notation at this size.
        QQmlExpression formatted(engine->rootContext(), root.get(), "Number(1938171).toLocaleString(Qt.locale(), 'f', 0)");
        const auto million = formatted.evaluate().toString();
        QVERIFY(!formatted.hasError());
        QVERIFY(!million.contains("e", Qt::CaseInsensitive));
        QString digits;
        for (const auto ch : million) if (ch.isDigit()) digits += ch;
        QCOMPARE(digits, QStringLiteral("1938171"));
        QVERIFY(item("updateIndexButton")->isVisible());
        QVERIFY(item("indexStatusLabel")->isVisible());
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-index-settings.png"));
        click(item("settingsCategory1"));
        QTest::qWait(100);
        auto *clear = item("clearUndoHistorySettingsButton");
        QVERIFY(clear);
        revealSetting(clear);
        QVERIFY(!clear->isEnabled());
        closeSettings();
    }

    void spaceAfterSaveAndToolbar() {
        click(entry(uri("sample.txt")));
        QCOMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        QSignalSpy saved(left, SIGNAL(columnsSaved()));
        QVERIFY(saved.isValid());
        click(findVisual(left, "saveColumnWidthsButton"));
        QCOMPARE(saved.count(), 1);
        const auto widths = settings->values().value("columnWidths").toList();
        QCOMPARE(widths.size(), 5);
        // Clearing only the displayed toast makes an accidental second save observable.
        root->setProperty("toastMessage", "");
        QSignalSpy preferencesChanged(settings.get(), &AppSettings::changed);
        for (int i = 0; i < 2; ++i) {
            QTest::keyClick(window, Qt::Key_Space);
            QTRY_VERIFY(controller->preview()->visible());
            QTest::keyClick(window, Qt::Key_Space);
            QTRY_VERIFY(!controller->preview()->visible());
        }
        QCOMPARE(saved.count(), 1);
        QCOMPARE(preferencesChanged.count(), 0);
        QVERIFY(root->property("toastMessage").toString().isEmpty());
        QCOMPARE(settings->values().value("columnWidths").toList(), widths);

        // A harmless toolbar button must not trap Space as a button activation.
        click(item("refreshButton"));
        QTRY_VERIFY(!controller->left()->loading());
        QCOMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(controller->preview()->visible());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!controller->preview()->visible());
        QCOMPARE(saved.count(), 1);
        QVERIFY(root->property("toastMessage").toString().isEmpty());
    }

    void spaceWhileEditing() {
        click(entry(uri("sample.txt")));
        QSignalSpy visibility(controller->preview(), &Preview::changed);
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        auto *address = item("addressField");
        QVERIFY(address);
        QTRY_VERIFY(address->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space);
        QCOMPARE(address->property("text").toString(), QStringLiteral(" "));
        QVERIFY(!controller->preview()->visible());

        click(item("searchField"));
        QTRY_VERIFY(item("searchField")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_Space);
        QCOMPARE(item("searchField")->property("text").toString(), QStringLiteral(" "));
        QVERIFY(!controller->preview()->visible());
        // Whitespace does not switch Main to the search results model.
        QVERIFY(!root->property("searching").toBool());
        click(item("settingsButton"));
        auto *panel = object("settingsDialog");
        QVERIFY(panel);
        QTRY_VERIFY(panel->property("opened").toBool());
        click(item("settingsCategory2"));
        QTRY_COMPARE(panel->property("category").toInt(), 2);
        QTest::qWait(100); // Allow the newly visible card's layout to settle before hit testing.
        auto *roots = item("rootsInput");
        QVERIFY(roots);
        QTRY_VERIFY(roots->isVisible());
        revealSetting(roots);
        click(roots);
        QTRY_VERIFY(roots->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Space);
        QCOMPARE(roots->property("text").toString(), QStringLiteral(" "));
        QTest::qWait(300); // Include the search debounce and shortcut delivery.
        QCOMPARE(visibility.count(), 0);
        QVERIFY(!controller->preview()->visible());
        closeSettings();
    }

    void blankMenuCreatesEmptyTextFile() {
        blankContext();
        auto *menu = object("blankContextMenu");
        auto *submenu = object("createSubmenu");
        QVERIFY(submenu);
        QVERIFY(!object("fileContextMenu")->property("visible").toBool());
        checkPopupBounds(menu);
        // Point at the submenu's real MenuItem so hover cannot close it while keyboard
        // navigation is in progress. Qt creates this item, so it has no objectName.
        QQuickItem *submenuItem = nullptr;
        for (auto *candidate : visualItems(window->contentItem(), QString{}))
            if (candidate->property("subMenu").value<QObject *>() == submenu)
                submenuItem = candidate;
        QVERIFY(submenuItem);
        // Click directly: moving and then clicking can race the submenu's hover timer.
        click(submenuItem);
        QTRY_VERIFY(submenu->property("opened").toBool());
        QTest::qWait(100); // Polish submenu delegate positions while pointer stays on its parent item.
        QTRY_VERIFY(item("newTextMenuItem"));
        auto *create = item("newTextMenuItem");
        QTest::mouseMove(window, create->mapToScene({40, create->height() / 2}).toPoint());
        click(create);
        QTRY_VERIFY(item("nameInput"));
        auto *name = item("nameInput");
        QVERIFY(name);
        QTRY_VERIFY(name->hasActiveFocus());
        QCOMPARE(root->property("inputKind").toString(), QStringLiteral("touch"));
        QTest::qWait(260); // Capture the settled dialog, not its enter transition.
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-name-dialog.png"));
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        for (char character : QByteArray("created by UI.txt"))
            QTest::keyClick(window, character);
        QSignalSpy finished(operations.get(), &Operations::finished);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 10000);
        QTRY_VERIFY(!operations->busy());
        QVERIFY2(operations->errors().isEmpty(), qPrintable(operations->errors().join('\n')));
        const QFileInfo created(fixture->path() + "/created by UI.txt");
        QVERIFY(created.isFile());
        QCOMPARE(created.size(), qint64(0));
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_COMPARE(controller->left()->count(), 3);
        QVERIFY(!menu->property("visible").toBool());
    }

    void restartFromSettings() {
        click(item("settingsButton"));
        auto *panel = object("settingsDialog");
        QVERIFY(panel);
        QTRY_VERIFY(panel->property("opened").toBool());
        click(item("settingsCategory3"));
        QTRY_COMPARE(panel->property("category").toInt(), 3);
        // Running from the build tree, nothing has replaced the program.
        QVERIFY(!controller->upgraded());
        QCOMPARE(controller->installedVersion(), QCoreApplication::applicationVersion());
        auto *restart = item("restartButton");
        QVERIFY(restart);
        revealSetting(restart);
        QVERIFY(restart->isEnabled());
        QSignalSpy requested(controller.get(), &Application::restartRequested);
        click(restart);
        QCOMPARE(requested.size(), 1);
        closeSettings();
    }
    void restartKeepsTabs() {
        controller->addTab(nook::normalizeUri(fixture->path()));
        controller->setGrid(true);
        controller->setActiveTab(0);
        const auto state = controller->state();
        QCOMPARE(state["tabs"].toArray().size(), 2);
        Application next(search.get(), operations.get(), settings.get(), false, nullptr, state);
        QCOMPARE(next.tabs().size(), 2);
        QCOMPARE(next.activeTab(), 0);
        QCOMPARE(next.state(), state);
        controller->closeTab(1);
    }

    void mountSettingsRequireConfirmation() {
        QTRY_VERIFY(!controller->diskMounts()->busy());
        click(item("settingsButton"));
        auto *panel = object("settingsDialog");
        QVERIFY(panel);
        QTRY_VERIFY(panel->property("opened").toBool());
        click(item("settingsCategory4"));
        QTRY_COMPARE(panel->property("category").toInt(), 4);
        QTRY_VERIFY(!controller->diskMounts()->busy());
        QTest::qWait(100);
        auto *apply = item("applyMountsButton");
        QVERIFY(apply);
        QVERIFY(!apply->isEnabled());
        // Exercise the confirmation UI with an in-memory choice only. Never click
        // authorization and never send any request to pkexec or the real helper.
        const QVariantMap disk{{"uuid", "0123456789ABCDEF"}, {"autoMount", false}, {"readOnly", false}};
        QVERIFY(QMetaObject::invokeMethod(panel, "changeMount", Q_ARG(QVariant, disk),
                                         Q_ARG(QVariant, true), Q_ARG(QVariant, true)));
        QTRY_VERIFY(apply->isEnabled());
        QSignalSpy backendState(controller->diskMounts(), &DiskMounts::changed);
        click(apply);
        auto *confirm = panel->findChild<QObject *>("mountConfirmDialog");
        QVERIFY(confirm);
        QTRY_VERIFY(confirm->property("opened").toBool());
        checkPopupBounds(confirm);
        QVERIFY(!controller->diskMounts()->busy());
        click(item("cancelMountApplyButton"));
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QCOMPARE(backendState.count(), 0);
        closeSettings();
    }

    void archiveMenuItems() {
        // A plain file can be compressed, not extracted; the one-click name comes from it.
        click(entry(uri("sample.txt")), Qt::RightButton);
        auto *menu = object("fileContextMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(item("compressMenuItem")->isVisible());
        QCOMPARE(item("compressZipMenuItem")->property("text").toString(), QStringLiteral("压缩为“sample.zip”"));
        QVERIFY(!item("extractHereMenuItem")->isVisible());
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("visible").toBool());

        QTemporaryDir other(QString(NOOK_BINARY_DIR) + "/archive-menu-XXXXXX");
        for (const char *name : {"相册.zip", "data.7z.001", "notes.txt"}) {
            QFile file(other.path() + "/" + name);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        }
        const auto at = [&](const char *name) { return QUrl::fromLocalFile(other.path() + "/" + name).toString(); };
        QVariantMap actions = controller->archiveActions({at("相册.zip")});
        QVERIFY(actions.value("extract").toBool());
        QCOMPARE(actions.value("folderName").toString(), QStringLiteral("相册"));
        actions = controller->archiveActions({at("相册.zip"), at("data.7z.001")});
        QVERIFY(actions.value("extract").toBool());
        QCOMPARE(actions.value("zipName").toString(), other.path().section('/', -1) + ".zip");
        QVERIFY(!controller->archiveActions({at("相册.zip"), at("notes.txt")}).value("extract").toBool());
        QVERIFY(!controller->archiveActions({"trash:///x"}).value("compress").toBool());
        const QStringList command = controller->archiveCommand("extract-here", {at("相册.zip")});
        QVERIFY(command.first().endsWith("nook-archive"));
        QCOMPARE(command.mid(1), (QStringList{"--extract-here", "--", other.path() + "/相册.zip"}));
    }

    void propertiesApplyRealPermissions() {
        const auto path = fixture->path() + "/sample.txt";
        QCOMPARE(::chmod(QFile::encodeName(path).constData(), 0600), 0);
        click(entry(uri("sample.txt")), Qt::RightButton);
        auto *menu = object("fileContextMenu");
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        click(item("filePropertiesMenuItem"));
        auto *dialog = object("propertiesDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(!controller->properties()->busy());
        const auto details = controller->properties()->details();
        QCOMPARE(details.value("name").toString(), QStringLiteral("sample.txt"));
        QCOMPARE(details.value("permissions").toInt(), 0600);
        QVERIFY2(details.value("editable").toBool(),
                 qPrintable(details.value("permissionsError").toString()));
        // Drag-selecting text in the dialog selects text: it must neither start a file drag in
        // the pane underneath nor drag the scrollable page itself around.
        QQuickItem *nameText = nullptr;
        for (auto *candidate : dialog->findChildren<QQuickItem *>())
            if (QString(candidate->metaObject()->className()).startsWith("QQuickTextEdit") &&
                candidate->property("text").toString() == "sample.txt")
                nameText = candidate;
        QVERIFY(nameText);
        // A short window makes the dialog page scrollable, which is when a drag used to move it.
        const auto fullSize = window->size();
        window->resize(fullSize.width(), 480);
        QTest::qWait(150); // let the rows re-lay out after the details arrived
        const auto handlers = window->findChildren<QObject *>();
        auto fileDragActive = [&] {
            for (auto *handler : handlers)
                if (QString(handler->metaObject()->className()) == "QQuickDragHandler" &&
                    handler->property("active").toBool())
                    return true;
            return false;
        };
        bool fileDrag = false;
        const auto from = nameText->mapToScene({2, nameText->height() / 2}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
        for (int i = 1; i <= 8; ++i) {
            QTest::mouseMove(window, from + QPoint(i * 8, i * 6), 15);
            fileDrag = fileDrag || fileDragActive();
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, from + QPoint(64, 48));
        auto *page = dialog->property("contentItem").value<QQuickItem *>()->property("contentItem").value<QQuickItem *>();
        QVERIFY(page);
        QVERIFY(page->property("contentHeight").toReal() > page->height());
        QCOMPARE(page->property("contentY").toReal(), 0.0);
        // Starting the drag just beside the text (on the label) must not drag the page either.
        const auto label = nameText->mapToScene({-30, nameText->height() / 2}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, label);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(window, label + QPoint(i * 4, -i * 12), 15);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, label + QPoint(32, -96));
        QTest::qWait(50);
        QCOMPARE(page->property("contentY").toReal(), 0.0);
        QVERIFY2(!fileDrag, "text selection in the properties dialog started a file drag");
        QVERIFY(!nameText->property("selectedText").toString().isEmpty());
        window->resize(fullSize);
        QTest::qWait(100);
        auto *grid = item("permissionGrid");
        QVERIFY(grid);
        QVERIFY(grid->isVisible());
        // Permission grid index 5 is group-read (0040); exercise its actual checkbox.
        auto *groupRead = item("permissionBit5");
        QVERIFY(groupRead);
        QVERIFY(!groupRead->property("checked").toBool());
        // Extra metadata rows (e.g. Hidden) can put the permission grid below the viewport.
        // Scroll it into view instead of clicking a clipped checkbox through the footer.
        page->setProperty("contentY", qMax(0.0, page->property("contentHeight").toReal() - page->height()));
        QTest::qWait(100);
        click(groupRead);
        QTRY_COMPARE(dialog->property("draftMode").toInt(), 0640);
        QCOMPARE(fileMode(path), 0600); // A draft must not mutate the file.
        auto *apply = item("applyPermissionsButton");
        QVERIFY(apply);
        QTRY_VERIFY(apply->isEnabled());
        QSignalSpy applied(controller->properties(), &FileProperties::permissionsApplied);
        click(apply);
        QTRY_COMPARE_WITH_TIMEOUT(applied.count(), 1, 10000);
        QTRY_VERIFY(!controller->properties()->busy());
        QCOMPARE(fileMode(path), 0640);
        QCOMPARE(controller->properties()->details().value("permissions").toInt(), 0640);
        QTRY_VERIFY(!apply->isEnabled());
        click(item("closePropertiesButton"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
    }

    void scaledWorkspaceAndPopups_data() {
        QTest::addColumn<double>("scale");
        QTest::newRow("125-percent") << 1.25;
        QTest::newRow("75-percent") << 0.75;
    }

    void scaledWorkspaceAndPopups() {
        QFETCH(double, scale);
        settings->set("uiScale", scale);
        auto *workspace = item("scaledWorkspace");
        QVERIFY(workspace);
        QTRY_COMPARE(workspace->scale(), scale);
        QTRY_VERIFY(qAbs(workspace->width() * scale - window->width()) < 1);
        QTRY_VERIFY(qAbs(workspace->height() * scale - window->height()) < 1);
        const auto scene = workspace->mapRectToScene(workspace->boundingRect());
        QVERIFY(qAbs(scene.width() - window->width()) < 1);
        QVERIFY(qAbs(scene.height() - window->height()) < 1);
        QTest::qWait(100); // QtQuick layouts polish asynchronously after a scale change.
        for (int i = 0; i < 2; ++i) {
            click(item("settingsButton"));
            auto *panel = object("settingsDialog");
            QVERIFY(panel);
            QTRY_VERIFY(panel->property("opened").toBool());
            auto *content = panel->property("contentItem").value<QQuickItem *>();
            QVERIFY(content);
            const auto mapped = content->mapRectToScene(content->boundingRect());
            QVERIFY(qAbs(mapped.width() / content->width() - scale) < 0.01);
            QVERIFY(qAbs(mapped.height() / content->height() - scale) < 0.01);
            checkPopupBounds(panel);
            closeSettings(); // Uses scene-mapped pointer coordinates at each scale.
        }
        blankContext(); // Near the bottom-right; must clamp in logical, not physical pixels.
        checkPopupBounds(object("blankContextMenu"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!object("blankContextMenu")->property("visible").toBool());
        click(entry(uri("sample.txt")), Qt::RightButton);
        QTRY_VERIFY(object("fileContextMenu")->property("opened").toBool());
        checkPopupBounds(object("fileContextMenu"));
        QTest::keyClick(window, Qt::Key_Escape);
    }

    // A new tab opens at the start folder (home by default), not where the current tab is.
    // "在此处打开 kitty" starts kitty in the folder, from the toolbar and from the blank menu.
    void terminalOpensHere() {
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        const QString log = bin.filePath("args");
        QFile fake(bin.filePath("kitty"));
        QVERIFY(fake.open(QIODevice::WriteOnly));
        fake.write(QStringLiteral("#!/bin/sh\n{ printf '%s\\n' \"$@\"; pwd; env; } > '%1'\n").arg(log).toUtf8());
        fake.close();
        fake.setPermissions(fake.permissions() | QFileDevice::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", bin.path().toUtf8() + ":" + path);
        // kitty quits on a variable that is not UTF-8, which a shell can leave behind.
        qputenv("NOOK_GARBLED", QByteArray("/home/\xe9\x83\x81\xb9/nook"));
        QSignalSpy notices(controller.get(), &Application::notice);
        click(item("toolbarTerminalButton"));
        QTRY_VERIFY(QFile::exists(log));
        qputenv("PATH", path);
        qunsetenv("NOOK_GARBLED");
        QFile args(log);
        QVERIFY(args.open(QIODevice::ReadOnly));
        const QByteArray seen = args.readAll();
        QVERIFY(notices.isEmpty());
        QVERIFY(seen.startsWith(("--directory\n" + fixture->path() + "\n" + fixture->path() + "\n").toUtf8()));
        QVERIFY(!seen.contains("NOOK_GARBLED"));
        QVERIFY(seen.contains("\nHOME="));
        // And from the blank area's menu.
        QFile::remove(log);
        qputenv("PATH", bin.path().toUtf8() + ":" + path);
        blankContext();
        click(item("blankTerminalMenuItem"));
        QTRY_VERIFY(QFile::exists(log));
        qputenv("PATH", path);
    }

    // The blank area's menu reloads the folder, as F5 does.
    void blankMenuRefreshes() {
        QSignalSpy loads(controller->left(), &DirectoryModel::statusChanged);
        blankContext();
        click(item("blankRefreshMenuItem"));
        QTRY_VERIFY(!object("blankContextMenu")->property("visible").toBool());
        QTRY_VERIFY(loads.size() >= 2);
        QTRY_VERIFY(!controller->left()->loading());
        QCOMPARE(controller->left()->count(), 2);
    }

    void newTabOpensStartFolder() {
        controller->navigate(uri("folder"));
        QTRY_COMPARE(controller->left()->uri(), uri("folder"));
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier);
        QTRY_COMPARE(controller->tabs().size(), 2);
        QCOMPARE(controller->activeTab(), 1);
        QCOMPARE(controller->left()->uri(), nook::normalizeUri(fixture->path()));
        click(item("newTabButton"));
        QTRY_COMPARE(controller->tabs().size(), 3);
        QCOMPARE(controller->left()->uri(), nook::normalizeUri(fixture->path()));
        controller->closeTab(2);
        controller->closeTab(1);
        controller->navigate(nook::normalizeUri(fixture->path()));
        QTRY_VERIFY(!controller->left()->loading());
    }

    // Colour tags: put on from the context menu's dots and Alt+number, shown as dots after the
    // name, a dot narrows the folder to its tag, the sidebar opens a tag's view, a tag can be
    // renamed, and nook's own renames carry an item's tags along.
    // The toolbar's size slider: list and grid each keep their own size, the dot rests at 100%
    // on the way past, and the interface scale no longer sizes the files.
    void viewZoomSlider() {
        auto *slider = item("viewZoomSlider");
        auto *knob = findVisual(slider, "zoomSliderKnob");
        QVERIFY(slider && knob);
        auto *settings = controller->settings();
        QCOMPARE(settings->values().value("listZoom").toDouble(), 1.0);
        auto *row = entry(uri("sample.txt"));
        QVERIFY(row);
        QCOMPARE(row->height(), 43.0);
        const QPointF dot = knob->mapToScene({knob->width() / 2, knob->height() / 2});
        const QPointF end = slider->mapToScene({slider->width() - 4, slider->height() / 2});
        auto drag = [&](QPointF from, QPointF to, auto during) {
            QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from.toPoint());
            for (int i = 1; i <= 10; ++i) {
                QTest::mouseMove(window, (from + (to - from) * i / 10).toPoint());
                QTest::qWait(10);
            }
            during();
            QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to.toPoint());
        };
        // Bigger as the dot moves, saved when let go.
        drag(dot, end, [&] {
            QTRY_COMPARE(root->property("listZoom").toDouble(), 1.6);
            QCOMPARE(settings->values().value("listZoom").toDouble(), 1.0);
            QTRY_COMPARE(entry(uri("sample.txt"))->height(), 69.0);
        });
        QTRY_COMPARE(settings->values().value("listZoom").toDouble(), 1.6);
        QCOMPARE(settings->values().value("gridZoom").toDouble(), 1.0);
        // The grid has its own size.
        controller->setGrid(true);
        QTRY_COMPARE(slider->property("value").toDouble(), 1.0);
        auto *grid = item("fileGrid");
        const qreal across = grid->width();
        auto tile = [&](qreal zoom) { return std::floor(across / std::max(1.0, std::floor(across / (176 * zoom)))); };
        QTRY_COMPARE(grid->property("cellWidth").toReal(), tile(1));
        QTRY_COMPARE(grid->property("cellHeight").toReal(), 180.0);
        QTest::qWait(400);
        const QPointF gridDot = knob->mapToScene({knob->width() / 2, knob->height() / 2});
        drag(gridDot, slider->mapToScene({4, slider->height() / 2}), [] {});
        QTRY_COMPARE(settings->values().value("gridZoom").toDouble(), 0.6);
        QTRY_COMPARE(grid->property("cellWidth").toReal(), tile(0.6));
        QCOMPARE(settings->values().value("listZoom").toDouble(), 1.6);
        // Past 100% the dot rests there.
        QTest::qWait(400);
        const QPointF small = knob->mapToScene({knob->width() / 2, knob->height() / 2});
        const qreal hundred = slider->property("railLeft").toReal() + slider->property("railWidth").toReal() * (1.0 - 0.6) / 1.4;
        drag(small, slider->mapToScene({hundred + 2, slider->height() / 2}), [] {});
        QTRY_COMPARE(settings->values().value("gridZoom").toDouble(), 1.0);
        // Ctrl and the wheel over the files.
        const QPointF over = grid->mapToScene({grid->width() / 2, grid->height() - 30});
        QWheelEvent wheel(over, window->mapToGlobal(over), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QGuiApplication::sendEvent(window, &wheel);
        QTRY_COMPARE(settings->values().value("gridZoom").toDouble(), 1.05);
        // A double-click goes back to 100%.
        QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, end.toPoint());
        QTRY_COMPARE(settings->values().value("gridZoom").toDouble(), 1.0);
        controller->setGrid(false);
        QTRY_COMPARE(slider->property("value").toDouble(), 1.6);
        // The interface scale sizes the rest of nook; the files keep their size on screen.
        settings->set("listZoom", 1.0);
        settings->set("uiScale", 1.25);
        QTRY_COMPARE(left->property("ls").toReal(), 0.8);
        QTRY_COMPARE(entry(uri("sample.txt"))->height(), 34.0);
        settings->set("uiScale", 1.0);
        QTRY_COMPARE(entry(uri("sample.txt"))->height(), 43.0);
    }

    void viewZoomFrames() {
        if (qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP"))
            QSKIP("Set NOOK_FRAME_DUMP to a folder to look at the file view's sizes.");
        const QString out = qEnvironmentVariable("NOOK_FRAME_DUMP");
        auto *settings = controller->settings();
        for (int i = 0; i < 8; ++i) {
            QFile file(fixture->path() + QString("/photo-%1.txt").arg(i));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        QTRY_COMPARE(controller->left()->count(), 10);
        TagStore::instance()->set({uri("sample.txt")}, "blue", true);
        auto shot = [&](const QString &name) {
            QTest::qWait(450);
            window->grabWindow().save(out + "/" + name + ".png");
        };
        settings->set("listZoom", 0.8);
        shot("zoom-list-80");
        settings->set("listZoom", 1.4);
        shot("zoom-list-140");
        controller->setGrid(true);
        settings->set("gridZoom", 0.6);
        shot("zoom-grid-60");
        settings->set("gridZoom", 1.6);
        shot("zoom-grid-160");
        // The slider held: the dot lifted, the size beside it.
        auto *slider = item("viewZoomSlider");
        auto *knob = findVisual(slider, "zoomSliderKnob");
        const QPointF dot = knob->mapToScene({knob->width() / 2, knob->height() / 2});
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, dot.toPoint());
        QTest::mouseMove(window, (dot - QPointF(8, 0)).toPoint());
        QTest::qWait(300);
        const QRect area = slider->mapRectToScene(QRectF(-60, -12, slider->width() + 120, slider->height() + 60)).toRect();
        window->grabWindow().copy(area).scaled(area.size() * 3, Qt::KeepAspectRatio, Qt::SmoothTransformation).save(out + "/zoom-slider-held.png");
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, (dot - QPointF(8, 0)).toPoint());
        controller->setGrid(false);
    }

    // The README's screenshots, of ~/nook-demo (see docs/screenshots). Run it on the real display:
    // NOOK_README_SHOTS=docs/screenshots QT_QPA_PLATFORM=wayland ./nook-followup-ui-tests readmeScreenshots
    void readmeScreenshots() {
        const QString out = qEnvironmentVariable("NOOK_README_SHOTS");
        if (out.isEmpty())
            QSKIP("Set NOOK_README_SHOTS to a folder to take the README's screenshots.");
        const QString demoRoot = QDir::homePath() + "/nook-demo";
        const QString demo = demoRoot + "/项目资料";
        if (!QFileInfo::exists(demo + "/02 设计素材/星空.jpg"))
            QSKIP("The demo folder ~/nook-demo/项目资料 is missing.");
        auto at = [&](const QString &relative) { return nook::normalizeUri(demo + (relative.isEmpty() ? "" : "/" + relative)); };
        auto row = [&](const QString &name) -> QQuickItem * {
            for (auto *candidate : visualItems(left, "fileEntry"))
                if (candidate->property("fileName").toString() == name && candidate->isVisible())
                    return candidate;
            return nullptr;
        };
        // A fixed size even where the compositor tiles windows.
        auto frame = [&](int width, int height) {
            window->setMinimumSize({width, height});
            window->setMaximumSize({width, height});
            window->resize(width, height);
            QTRY_COMPARE(window->size(), QSize(width, height));
        };
        // The pointer rests on a blank spot, so no tooltip covers the picture.
        auto shot = [&](const QString &name, QPoint rest = {}) {
            if (rest.isNull())
                rest = QPoint(window->width() - 400, window->height() - 60);
            QTest::mouseMove(window, rest);
            QTest::qWait(1200);
            QVERIFY(window->grabWindow().save(out + "/" + name + ".png"));
        };
        auto go = [&](const QString &relative) {
            controller->navigate(at(relative));
            QTRY_VERIFY(!controller->left()->loading());
            QTest::qWait(200);
        };
        // Real thumbnails: the worker is nook, not this test program.
        engine->removeImageProvider("thumb");
        engine->addImageProvider("thumb", new ThumbnailProvider(QCoreApplication::applicationDirPath() + "/nook"));
        settings->set("quickAccess", QStringList{at("")});
        controller->refreshPlaces();
        settings->set("roots", QStringList{demoRoot});
        settings->set("animations", true);
        search->setRoots({demoRoot});
        search->start();
        // The window searches through its own session of the index.
        controller->search()->setRoots({demoRoot});
        auto *tags = TagStore::instance();
        tags->rename("red", "紧急");
        tags->rename("orange", "进行中");
        tags->rename("green", "已完成");
        tags->rename("blue", "参考");
        tags->rename("purple", "灵感");
        tags->set({at("项目说明.md"), at("05 导出")}, "red", true);
        tags->set({at("03 源代码"), at("nook 使用指南.txt")}, "orange", true);
        tags->set({at("01 文档"), at("04 归档")}, "green", true);
        tags->set({at("01 文档/nook 安装说明.md"), at("01 文档/nook 快捷键.txt")}, "blue", true);
        tags->set({at("02 设计素材/星空.jpg"), at("02 设计素材/nook 图标.png"), at("02 设计素材/落日.jpg")}, "purple", true);
        tags->set({at("02 设计素材/星空.jpg")}, "yellow", true);

        // 1. Overview: the grid of design material, a picture selected, the details pane beside it.
        frame(1600, 1000);
        root->setProperty("roomy", true);
        settings->set("gridZoom", 1.15);
        controller->setGrid(true);
        go("02 设计素材");
        QTRY_VERIFY(row("星空.jpg"));
        click(row("星空.jpg"));
        QTRY_VERIFY(item("detailsImage") && item("detailsImage")->property("status").toInt() == 1);
        shot("overview");

        // 2. Colour tags: the list with its dots, a file's menu with the tag row.
        root->setProperty("roomy", false);
        frame(1400, 900);
        controller->setGrid(false);
        go("");
        QTRY_VERIFY(row("项目说明.md"));
        click(row("项目说明.md"), Qt::RightButton);
        QTRY_VERIFY(object("fileContextMenu")->property("opened").toBool());
        shot("tags", QPoint(520, 720)); // off the menu, so no item is lit
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!object("fileContextMenu")->property("visible").toBool());

        // 3. Dual pane, in the light theme.
        settings->set("theme", "light");
        controller->setDual(true);
        controller->right()->navigate(at("01 文档"));
        QTRY_VERIFY(!controller->right()->loading());
        click(row("项目说明.md"));
        shot("dual-pane");
        controller->setDual(false);
        settings->set("theme", "dark");

        // 4. The index: every "nook" under the demo folder, with where it is.
        QTRY_VERIFY_WITH_TIMEOUT(search->indexed() > 10 && !search->scanning(), 20000);
        auto *field = object("searchField");
        field->setProperty("text", "nook");
        QTest::qWait(400);
        QTRY_VERIFY(!search->model()->loading());
        // The index may still be settling its last write: ask again, as typing would.
        QTest::qWait(1000);
        QMetaObject::invokeMethod(root.get(), "runSearch");
        QTRY_VERIFY(controller->search()->model()->count() > 3);
        shot("index-search");
        field->setProperty("text", "");
        QTest::qWait(300);

        // 5. Space previews a picture.
        go("02 设计素材");
        controller->setGrid(true);
        QTRY_VERIFY(row("落日.jpg"));
        click(row("落日.jpg"));
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(item("previewPanel") && item("previewPanel")->isVisible());
        shot("preview");
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!item("previewPanel")->isVisible());
        controller->setGrid(false);

        // 6. Settings, About: the icon, the version and the restart into an upgrade.
        auto *settingsPanel = object("settingsDialog");
        settingsPanel->setProperty("category", 3);
        QMetaObject::invokeMethod(settingsPanel, "open");
        QTRY_VERIFY(settingsPanel->property("opened").toBool());
        shot("about", QPoint(60, window->height() - 60));
        QMetaObject::invokeMethod(settingsPanel, "close");
        window->setMinimumSize({0, 0});
        window->setMaximumSize({16777215, 16777215});
    }

    void colourTags() {
        auto *tags = TagStore::instance();
        const QString sample = uri("sample.txt");
        QCOMPARE(tags->tagsOf(sample), QStringList());
        click(entry(sample), Qt::RightButton);
        auto *menu = object("fileContextMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::qWait(100);
        click(item("tagMenuDot_red"));
        QCOMPARE(tags->tagsOf(sample), QStringList{"red"});
        QVERIFY(menu->property("visible").toBool()); // stays open for another
        const QString dump = qEnvironmentVariable("NOOK_FRAME_DUMP");
        if (!dump.isEmpty())
            window->grabWindow().save(dump + "/tag-menu.png");
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        // The dot after the name narrows the folder to the tag; the header chip undoes it.
        QQuickItem *dot = nullptr;
        QTRY_VERIFY((dot = item("tagDot")) && dot->isVisible());
        click(dot);
        QTRY_COMPARE(controller->left()->tagFilter(), QString("red"));
        QTRY_COMPARE(controller->left()->count(), 1);
        auto *chip = item("tagFilterChip");
        QTRY_VERIFY(chip && chip->isVisible());
        click(chip);
        QTRY_COMPARE(controller->left()->count(), 2);
        QCOMPARE(controller->left()->tagFilter(), QString());
        // Alt+2 puts the second colour on the selection.
        click(entry(sample));
        QTRY_COMPARE(controller->left()->selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_2, Qt::AltModifier);
        QTRY_COMPARE(tags->tagsOf(sample), (QStringList{"red", "orange"}));
        // The sidebar's red row opens the tag's view, listing it with where it is.
        QQuickItem *red = nullptr;
        for (auto *row : visualItems(item("sidebar"), "tagPlace"))
            if (row->property("tag").toMap().value("id") == "red")
                red = row;
        QVERIFY(red);
        QCOMPARE(red->property("tag").toMap().value("count").toInt(), 1);
        auto *places = item("sidebarScroll")->property("contentItem").value<QQuickItem *>();
        places->setProperty("contentY", red->mapToItem(places->property("contentItem").value<QQuickItem *>(), {0, 0}).y() - 20);
        QTest::qWait(100);
        click(red);
        QTRY_COMPARE(controller->left()->uri(), QString("tag:red"));
        QTRY_COMPARE(controller->left()->count(), 1);
        QCOMPARE(controller->left()->entry(0).value("fileUri").toString(), sample);
        if (!dump.isEmpty()) {
            QTest::qWait(300);
            window->grabWindow().save(dump + "/tag-view.png");
        }
        // Renamed from its menu: the colour stays, the name changes everywhere.
        QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, red->mapToScene({40, red->height() / 2}).toPoint());
        QTRY_VERIFY(object("tagMenu")->property("opened").toBool());
        QTest::qWait(100);
        click(item("renameTagMenuItem"));
        auto *input = item("tagNameInput");
        QTRY_VERIFY(input && input->hasActiveFocus());
        for (const char c : QByteArray("Urgent"))
            QTest::keyClick(window, c);
        click(item("saveTagNameButton"));
        QCOMPARE(tags->nameOf("red"), QString("Urgent"));
        QTRY_COMPARE(controller->left()->title(), QString("Urgent"));
        tags->rename("red", {});
        QCOMPARE(tags->nameOf("red"), QString("红色"));
        // Renamed by nook, the file keeps its tags.
        controller->navigate(nook::normalizeUri(fixture->path()));
        QTRY_VERIFY(!controller->left()->loading());
        QSignalSpy done(operations.get(), &Operations::finished);
        operations->run("rename", {sample}, {}, "renamed.txt");
        QTRY_COMPARE(done.size(), 1);
        QTRY_COMPARE(tags->tagsOf(uri("renamed.txt")), (QStringList{"red", "orange"}));
        QCOMPARE(tags->tagsOf(sample), QStringList());
        tags->clear({uri("renamed.txt")});
        operations->run("rename", {uri("renamed.txt")}, {}, "sample.txt");
        QTRY_COMPARE(done.size(), 2);
        QTRY_COMPARE(controller->left()->count(), 2);
    }

    // The details pane: only in a maximized window; the selection's preview, facts and tags,
    // and its three actions.
    void detailsPane() {
        auto *pane = item("detailsPane");
        QVERIFY(pane);
        QVERIFY(!pane->isVisible());
        QVERIFY(!item("detailsPaneButton")->isVisible());
        // A window that covers its screen counts as maximized (niri's full-width column).
        QVERIFY(root->property("fillsScreen").toBool());
        window->resize(1600, 1000);
        root->setProperty("roomy", true); // as maximized on a wide screen
        QTRY_VERIFY(pane->isVisible());
        QTRY_COMPARE(pane->width(), 304.0);
        const QString sample = uri("sample.txt");
        click(entry(sample));
        QTRY_COMPARE(item("detailsName")->property("text").toString(), QString("sample.txt"));
        QTRY_VERIFY(item("detailsText")->isVisible());
        QVERIFY(item("detailsText")->property("text").toString().contains("Followup preview fixture"));
        QTRY_VERIFY(controller->facts().value("sizeText").toString().contains("25 字节"));
        click(item("detailsCopyPath"));
        QCOMPARE(QGuiApplication::clipboard()->text(), fixture->path() + "/sample.txt");
        click(item("detailsTag_green"));
        QCOMPARE(TagStore::instance()->tagsOf(sample), QStringList{"green"});
        if (!qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP")) {
            settings->set("theme", qEnvironmentVariable("NOOK_FRAME_THEME", "dark"));
            QTest::qWait(400);
            window->grabWindow().save(qEnvironmentVariable("NOOK_FRAME_DUMP") + "/details.png");
        }
        TagStore::instance()->clear({sample});
        // Its left edge drags its width.
        auto *grip = item("detailsGrip");
        const QPointF edge = grip->mapToScene({grip->width() / 2, grip->height() / 2});
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, edge.toPoint());
        for (int i = 1; i <= 10; ++i) {
            QTest::mouseMove(window, (edge - QPointF(8.0 * i, 0)).toPoint());
            QTest::qWait(10);
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, (edge - QPointF(80, 0)).toPoint());
        QTRY_COMPARE(settings->values().value("detailsWidth").toInt(), 384);
        QTRY_COMPARE(pane->width(), 384.0);
        settings->set("detailsWidth", 304);
        click(item("detailsNewTab"));
        QTRY_COMPARE(controller->tabs().size(), 2);
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{sample});
        controller->closeTab(1);
        // Hidden from its toolbar button; shown again the same way.
        click(item("detailsPaneButton"));
        QTRY_VERIFY(!pane->isVisible());
        click(item("detailsPaneButton"));
        QTRY_VERIFY(pane->isVisible());
        root->setProperty("roomy", false);
        QTRY_VERIFY(!pane->isVisible());
        window->resize(1280, 820);
    }

    // Past the last column a row is still the row: a click there selects it.
    void clickPastColumnsSelects() {
        // Narrow columns stop well before the pane's edge.
        left->setProperty("localWidths", QVariantList{220, 120, 90, 80});
        QTRY_VERIFY(left->width() > left->property("columnsWidth").toReal() + 120);
        auto *row = entry(uri("sample.txt"));
        QVERIFY(row);
        const QPointF past = row->mapToScene({left->property("columnsWidth").toReal() + 60, row->height() / 2});
        QVERIFY(past.x() < left->mapToScene({left->width() - 30, 0}).x());
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, past.toPoint());
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        left->setProperty("localWidths", QVariantList{});
    }

    // The sidebar: sections and colour tags move by dragging, and its edge drags its width;
    // narrow, disks go by their short names.
    void sidebarArrangement() {
        auto drag = [this](QQuickItem *from, qreal dy) {
            const QPointF start = from->mapToScene({from->width() / 2, from->height() / 2});
            QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start.toPoint());
            for (int i = 1; i <= 12; ++i) {
                QTest::mouseMove(window, (start + QPointF(0, dy * i / 12)).toPoint());
                QTest::qWait(10);
            }
            QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, (start + QPointF(0, dy)).toPoint());
        };
        auto *sidebar = item("sidebar");
        // Tags above the quick-access places.
        auto *tagsHeader = findVisual(sidebar, "sectionHeader_tags");
        auto *places = findVisual(sidebar, "sectionHeader_places");
        QVERIFY(tagsHeader && places);
        drag(tagsHeader, places->mapToItem(tagsHeader, 0, 0).y());
        QTRY_COMPARE(settings->values().value("sidebarSections").toStringList(), (QStringList{"tags", "places", "disks"}));
        settings->set("sidebarSections", QStringList{"places", "tags", "disks"});
        QTest::qWait(100);
        // Blue to the top of the tags.
        QQuickItem *blue = nullptr, *red = nullptr;
        for (auto *row : visualItems(sidebar, "tagPlace")) {
            const auto id = row->property("tag").toMap().value("id").toString();
            if (id == "blue") blue = row;
            if (id == "red") red = row;
        }
        QVERIFY(blue && red);
        auto *scroll = item("sidebarScroll")->property("contentItem").value<QQuickItem *>();
        scroll->setProperty("contentY", red->mapToItem(scroll->property("contentItem").value<QQuickItem *>(), {0, 0}).y() - 40);
        QTest::qWait(100);
        drag(blue, red->mapToItem(blue, 0, 0).y() - 6);
        QTRY_COMPARE(TagStore::instance()->tags().first().toMap().value("id").toString(), QString("blue"));
        TagStore::instance()->move("blue", 4);
        QCOMPARE(TagStore::instance()->tags().at(4).toMap().value("id").toString(), QString("blue"));
        // The edge: narrower, and disks shorten their names.
        auto *grip = item("sidebarGrip");
        QVERIFY(grip);
        const QPointF edge = grip->mapToScene({grip->width() / 2, grip->height() / 2});
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, edge.toPoint());
        for (int i = 1; i <= 10; ++i) {
            QTest::mouseMove(window, (edge - QPointF(5.0 * i, 0)).toPoint());
            QTest::qWait(10);
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, (edge - QPointF(50, 0)).toPoint());
        QTRY_COMPARE(settings->values().value("sidebarWidth").toInt(), 174);
        QTRY_VERIFY(sidebar->property("narrow").toBool());
        QTRY_COMPARE(sidebar->width(), 174.0);
        if (!qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP")) {
            QTest::qWait(300);
            window->grabWindow().save(qEnvironmentVariable("NOOK_FRAME_DUMP") + "/sidebar-narrow.png");
        }
        settings->set("sidebarWidth", 224);
        QTRY_VERIFY(!sidebar->property("narrow").toBool());
    }

    void middleClickClosesTab() {
        controller->addTab(uri("folder"));
        QTRY_COMPARE(controller->tabs().size(), 2);
        QTest::qWait(50);
        const auto cards = visualItems(window->contentItem(), "tabCard");
        QCOMPARE(cards.size(), 2);
        QQuickItem *second = cards[0]->mapToScene({0, 0}).x() > cards[1]->mapToScene({0, 0}).x() ? cards[0] : cards[1];
        // Away from the close button at the right end of the tab.
        QTest::mouseClick(window, Qt::MiddleButton, Qt::NoModifier, second->mapToScene({30, second->height() / 2}).toPoint());
        QTRY_COMPARE(controller->tabs().size(), 1);
    }

    // Dragging a tab sideways moves it among the others; the strip itself stays put.
    void dragReordersTabs() {
        controller->addTab(uri("folder"));
        controller->addTab(nook::parentUri(nook::normalizeUri(fixture->path())));
        QTRY_COMPARE(controller->tabs().size(), 3);
        controller->setActiveTab(0);
        QTest::qWait(50);
        auto ordered = [this] {
            auto cards = visualItems(window->contentItem(), "tabCard");
            std::sort(cards.begin(), cards.end(), [](QQuickItem *a, QQuickItem *b) {
                return a->mapToScene({0, 0}).x() < b->mapToScene({0, 0}).x();
            });
            return cards;
        };
        auto uris = [this] {
            QStringList list;
            for (const auto &tab : controller->tabs())
                list << tab.toMap().value("uri").toString();
            return list;
        };
        const QStringList before = uris();
        const auto cards = ordered();
        QCOMPARE(cards.size(), 3);
        const QPointF start = cards[0]->mapToScene({30, cards[0]->height() / 2});
        const qreal step = cards[1]->mapToScene({0, 0}).x() - cards[0]->mapToScene({0, 0}).x();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start.toPoint());
        // Across the second tab, onto the third.
        for (int i = 1; i <= 20; ++i) {
            QTest::mouseMove(window, (start + QPointF(step * 2.2 * i / 20, 0)).toPoint());
            QTest::qWait(10);
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, (start + QPointF(step * 2.2, 0)).toPoint());
        QTRY_COMPARE(uris(), (QStringList{before[1], before[2], before[0]}));
        QCOMPARE(controller->activeTab(), 2);
        auto *strip = cards[0]->parentItem()->parentItem()->parentItem(); // card, tab, content, list
        QCOMPARE(strip->property("contentX").toReal(), strip->property("originX").toReal());
        // Back in place on the strip after letting go.
        QTRY_COMPARE(ordered()[2]->property("x").toReal(), 0.0);
        controller->closeTab(2);
        controller->closeTab(1);
    }

    // The window's ✕ sits in the top-right corner, beside the toolbar buttons, and closes it.
    void closeButtonClosesWindow() {
        auto *close = item("windowCloseButton");
        auto *settingsButton = item("settingsButton");
        QVERIFY(close && settingsButton);
        const auto rect = close->mapRectToScene(close->boundingRect());
        const auto beside = settingsButton->mapRectToScene(settingsButton->boundingRect());
        QVERIFY2(window->width() - rect.right() < 24, qPrintable(QString::number(window->width() - rect.right())));
        QVERIFY(rect.top() < 30);
        QCOMPARE(rect.height(), beside.height());
        QVERIFY(rect.left() > beside.right());
        click(close);
        QTRY_VERIFY(!window->isVisible());
    }

    // Delete goes straight to the trash; only permanent deletion asks, in nook's own dialog.
    void trashAsksNothing() {
        auto *dialog = object("deleteDialog");
        QVERIFY(dialog);
        controller->left()->selectUri(uri("sample.txt"));
        QTRY_COMPARE(controller->left()->selectedCount(), 1);
        window->requestActivate();
        QTest::keyClick(window, Qt::Key_Delete);
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(fixture->path() + "/sample.txt"), 10000);
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(!operations->busy());
        QVERIFY2(operations->errors().isEmpty(), qPrintable(operations->errors().join("\n")));

        // The watcher may still be reloading after the trash task finished. selectUri
        // defers while loading, so a count of one could still be the deleted file.
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_COMPARE(controller->left()->count(), 1);
        controller->left()->selectUri(uri("folder"));
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{uri("folder")});
        QTest::keyClick(window, Qt::Key_Delete, Qt::ShiftModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(dialog->property("danger").toBool());
        QVERIFY(dialog->property("message").toString().contains("folder"));
        checkPopupBounds(dialog);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(QFileInfo::exists(fixture->path() + "/folder"));

        QVariant label;
        QVERIFY(QMetaObject::invokeMethod(root.get(), "deleteItemLabel", Q_RETURN_ARG(QVariant, label),
                                          Q_ARG(QVariant, QStringLiteral("trash:///%E6%96%87%E6%A1%A3"))));
        QCOMPARE(label.toString(), QStringLiteral("文档"));
    }

    void deletedRowLeavesNoPaintedCopy_data() {
        QTest::addColumn<bool>("gridMode");
        QTest::addColumn<bool>("animations");
        QTest::addColumn<bool>("settleFirst");
        for (bool gridMode : {false, true})
            for (bool animations : {false, true})
                for (bool settleFirst : {false, true})
                    QTest::newRow(qPrintable(QString("%1-%2-%3")
                        .arg(gridMode ? "grid" : "list", animations ? "animated" : "instant",
                             settleFirst ? "settled" : "interrupted"))) << gridMode << animations << settleFirst;
    }
    // Check actual pixels as well as geometry: Qt can cull a pooled item without changing
    // QQuickItem::isVisible(), so that property alone cannot prove there is painted residue.
    void deletedRowLeavesNoPaintedCopy() {
        QFETCH(bool, gridMode);
        QFETCH(bool, animations);
        QFETCH(bool, settleFirst);
        settings->set("theme", "dark"); // Fixed contrast for the rendered-ink comparison below.
        controller->setGrid(gridMode);
        settings->set("animations", animations);
        for (const char *name : {"alpha", "beta", "gamma", "delta"})
            QVERIFY(QDir().mkpath(fixture->path() + "/" + name));
        controller->left()->refresh();
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_VERIFY(entry(uri("beta")));
        if (settleFirst)
            QTest::qWait(600);
        controller->left()->selectUri(uri("beta"));
        QTRY_COMPARE(controller->left()->selectedCount(), 1);
        window->requestActivate();
        QTest::keyClick(window, Qt::Key_Delete);
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(fixture->path() + "/beta"), 10000);
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_COMPARE(controller->left()->count(), 5);

        auto *view = item(gridMode ? "fileGrid" : "fileList");
        QVERIFY(view);
        auto *content = view->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        QTest::mouseMove(window, QPoint(2, 2));
        controller->left()->clearSelection();
        QTest::qWait(700); // Past add/remove, displaced, reflow and highlight animations.
        const auto imageRect = view->mapRectToScene(QRectF(0, 0, 300, 300));
        auto capture = [&] {
            window->update();
            QTest::qWait(60);
            auto image = window->grabWindow();
            const auto dpr = image.devicePixelRatio();
            image = image.copy(QRect(qRound(imageRect.x() * dpr), qRound(imageRect.y() * dpr),
                                     qRound(imageRect.width() * dpr), qRound(imageRect.height() * dpr)));
            // Ignore low-contrast hover-plate fading; compare the actual text/icon ink.
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x) {
                    const auto pixel = image.pixel(x, y);
                    image.setPixel(x, y, qRed(pixel) > 140 || qGreen(pixel) > 140 || qBlue(pixel) > 140
                                            ? qRgb(255, 255, 255) : qRgb(0, 0, 0));
                }
            return image;
        };
        const auto before = capture();
        QVERIFY(!before.isNull());
        // Retired delegates must not contribute text/icons to the viewport.
        for (auto *row : content->childItems())
            if (row->objectName() == "fileEntry" &&
                (row->property("pooled").toBool() || row->property("removing").toBool()))
                row->setVisible(false);
        const auto after = capture();
        QCOMPARE(before.size(), after.size());
        int changedInk = 0;
        for (int y = 0; y < before.height(); ++y)
            for (int x = 0; x < before.width(); ++x)
                changedInk += before.pixel(x, y) != after.pixel(x, y);
        // Allow a few antialias threshold crossings as the hover background fades, but
        // never the tens/hundreds of ink pixels contributed by a leftover label/icon.
        const int tolerance = qCeil(8 * qPow(window->devicePixelRatio(), 2));
        QVERIFY2(changedInk <= tolerance, qPrintable(QString("Retired rows painted %1 ink pixels").arg(changedInk)));

        // Every survivor must occupy the view's computed cell, not a frozen transition position.
        const int columns = gridMode ? qMax(1, int(view->width() / view->property("cellWidth").toReal())) : 1;
        const qreal rowHeight = gridMode ? view->property("cellHeight").toReal() : left->property("rowHeight").toReal();
        for (int i = 0; i < controller->left()->count(); ++i) {
            QQuickItem *row = nullptr;
            QVERIFY(QMetaObject::invokeMethod(view, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, i)));
            QVERIFY(row && row->isVisible());
            QCOMPARE(row->property("index").toInt(), i);
            const qreal expectedX = gridMode ? (i % columns) * view->property("cellWidth").toReal() : 0;
            QVERIFY(qAbs(row->x() - expectedX) < 1);
            QVERIFY2(qAbs(row->y() - (i / columns) * rowHeight) < 1,
                     qPrintable(QString("%1: y=%2 expected=%3").arg(row->property("fileName").toString())
                                    .arg(row->y()).arg((i / columns) * rowHeight)));
            QCOMPARE(row->opacity(), 1.0);
            QCOMPARE(row->scale(), 1.0);
        }
    }

    void selectionMode() {
        auto *folderRow = entry(uri("folder"));
        auto *sampleRow = entry(uri("sample.txt"));
        QVERIFY(folderRow && sampleRow);
        click(item("selectionModeButton"));
        QTRY_VERIFY(root->property("selectionMode").toBool());
        QTRY_VERIFY(item("pickMark") && item("pickMark")->isVisible());
        auto *model = controller->left();
        // A click toggles one item and keeps the others.
        click(sampleRow);
        QTRY_COMPARE(model->selectedCount(), 1);
        click(folderRow);
        QTRY_COMPARE(model->selectedCount(), 2);
        click(sampleRow);
        QTRY_COMPARE(model->selectedUris(), QStringList{uri("folder")});
        QVERIFY(item("paneCount")->property("text").toString().startsWith(QStringLiteral("已选 1 /")));
        auto *area = item("emptyAreaPointer");
        const QPoint blank = area->mapToScene({area->width() - 40, area->height() - 40}).toPoint();
        // A drag that starts on an item draws a band (no file drag); it flips what it covers.
        auto band = [&](QPoint from, QPoint to) {
            QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
            for (int i = 1; i <= 8; ++i)
                QTest::mouseMove(window, from + (to - from) * i / 8);
            QTRY_VERIFY(item("selectionBand")->isVisible());
            QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to);
            QTRY_VERIFY(!item("selectionBand")->isVisible());
        };
        const QPoint onSample = sampleRow->mapToScene({60, sampleRow->height() / 2}).toPoint();
        const QPoint onFolder = folderRow->mapToScene({60, folderRow->height() / 2}).toPoint();
        band(onSample, onSample + QPoint(30, 4)); // sample was not picked: now it is
        QTRY_COMPARE(model->selectedCount(), 2);
        QVERIFY(window->grabWindow().save(QString(NOOK_BINARY_DIR) + "/ui-selection-mode.png"));
        band(onSample, onFolder + QPoint(30, 0)); // both were picked: both let go
        QTRY_COMPARE(model->selectedCount(), 0);
        band(onFolder, onFolder + QPoint(30, 4));
        QTRY_COMPARE(model->selectedUris(), QStringList{uri("folder")});
        // A left click on blank space clears the picks.
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, blank);
        QTRY_COMPARE(model->selectedCount(), 0);
        // Esc leaves the mode and keeps the selection.
        click(sampleRow);
        click(folderRow);
        QTRY_COMPARE(model->selectedCount(), 2);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!root->property("selectionMode").toBool());
        QCOMPARE(model->selectedCount(), 2);
        QVERIFY(!item("pickMark") || !item("pickMark")->isVisible());
        // Ordinary clicks again: blank space clears.
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, blank);
        QTRY_COMPARE(model->selectedCount(), 0);
    }

    void detailColumnsStartBand() {
        // In the list view only the name drags files; the other cells start a band, as in Explorer.
        auto *sampleRow = entry(uri("sample.txt"));
        QVERIFY(sampleRow);
        const qreal dateX = 9 + left->property("columnsWidth").toReal() - 150;
        const QPoint start = sampleRow->mapToScene({dateX, sampleRow->height() / 2}).toPoint();
        const QPoint end = start - QPoint(0, int(sampleRow->height()));
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        for (int i = 1; i <= 8; ++i)
            QTest::mouseMove(window, start + (end - start) * i / 8);
        QTRY_VERIFY(item("selectionBand")->isVisible());
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_COMPARE(controller->left()->selectedCount(), 2);
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, start); // a click there still selects the row
        QTRY_COMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
    }

    void dropOnPathSegment() {
        QVERIFY(QDir().mkpath(fixture->path() + "/folder/inner"));
        for (const auto &name : {"one.txt", "two.txt"}) {
            QFile file(fixture->path() + "/folder/inner/" + name);
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        controller->navigate(uri("folder/inner"));
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_VERIFY(crumb("folder"));
        const QString rootTitle = QFileInfo(fixture->path()).fileName();
        QTRY_VERIFY(crumb(rootTitle));
        // Dropped promptly on a segment further up: moved there, and the view stays put.
        auto *probe = dragProbe({uri("folder/inner/one.txt")});
        QVERIFY(probe);
        hoverAt(probe, crumb(rootTitle));
        QTRY_VERIFY(root->property("dropHintText").toString().startsWith(QStringLiteral("移动到")));
        QVERIFY(QMetaObject::invokeMethod(probe, "release"));
        QTRY_VERIFY(QFile::exists(fixture->path() + "/one.txt"));
        QVERIFY(!QFile::exists(fixture->path() + "/folder/inner/one.txt"));
        QCOMPARE(controller->activePane()->uri(), uri("folder/inner"));
        QCOMPARE(root->property("dropHintText").toString(), QString());
        delete probe;
        // Resting on a segment opens it; the trail holds still meanwhile (the deeper segment
        // stays), and dropping there then moves into it.
        probe = dragProbe({uri("folder/inner/two.txt")});
        hoverAt(probe, crumb("folder"));
        QTRY_COMPARE(controller->activePane()->uri(), uri("folder"));
        QVERIFY(crumb("inner"));
        QVERIFY(QMetaObject::invokeMethod(probe, "release"));
        QTRY_VERIFY(QFile::exists(fixture->path() + "/folder/two.txt"));
        QTRY_VERIFY(!crumb("inner")); // released: the trail follows the location again
        delete probe;
    }

    void fileDragRunsToTheEnd() {
        // The drag starts a moment after it is requested (the offscreen platform then ends it at
        // once): requesting it must not cancel it, and its end must come back without a script error.
        QSignalSpy warnings(engine.get(), &QQmlEngine::warnings);
        root->setProperty("springMoved", true);
        QVERIFY(QMetaObject::invokeMethod(root.get(), "startFileDrag", Q_ARG(QVariant, QStringList{uri("sample.txt")}),
                                          Q_ARG(QVariant, QStringLiteral("file"))));
        auto *source = item("fileDragSource");
        QVERIFY(source);
        QCOMPARE(root->property("springOrigin").toMap().value("uri").toString(), controller->activePane()->uri());
        QTRY_VERIFY(root->property("springOrigin").isNull() || !root->property("springOrigin").isValid());
        QVERIFY(!QQmlProperty::read(source, "Drag.active", qmlContext(source)).toBool());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().first().value<QList<QQmlError>>().first().toString()));
    }

    void restingOnEllipsisClimbs() {
        QVERIFY(QDir().mkpath(fixture->path() + "/folder/inner"));
        controller->navigate(uri("folder/inner"));
        QTRY_VERIFY(!controller->left()->loading());
        const auto trail = controller->activePane()->breadcrumbs();
        QVERIFY(trail.size() > 2 && trail[1].toMap()["title"].toString() == QStringLiteral("…"));
        const QString first = trail[1].toMap()["uri"].toString();
        QTRY_VERIFY(crumb(QStringLiteral("…")));
        auto *probe = dragProbe({uri("sample.txt")});
        QVERIFY(probe);
        hoverAt(probe, crumb(QStringLiteral("…")));
        QTRY_COMPARE(controller->activePane()->uri(), first);
        QTRY_VERIFY(first.startsWith(controller->activePane()->uri()) && controller->activePane()->uri() != first);
        QVERIFY(QMetaObject::invokeMethod(probe, "abandon")); // never drop outside the fixture
        delete probe;
    }

    void hoverOpensFoldersAndPlaces() {
        QVERIFY(QDir().mkpath(fixture->path() + "/folder/deeper/deepest"));
        settings->set("quickAccess", QStringList{uri("folder/deeper")});
        settings->set("quickAccessOrder", QStringList{uri("folder/deeper")});
        auto *probe = dragProbe({uri("sample.txt")});
        QVERIFY(probe);
        // A folder in the list opens after a moment.
        hoverAt(probe, entry(uri("folder")), {-200, 0});
        QTRY_COMPARE(controller->activePane()->uri(), uri("folder"));
        QTRY_VERIFY(entry(uri("folder/deeper")));
        // The pointer now rests on "deeper" in the new listing: nothing opens until it moves.
        hoverAt(probe, entry(uri("folder/deeper")), {-200, 0});
        QTest::qWait(1200);
        QCOMPARE(controller->activePane()->uri(), uri("folder"));
        hoverAt(probe, entry(uri("folder/deeper")), {-180, 2});
        QTRY_COMPARE(controller->activePane()->uri(), uri("folder/deeper"));
        // A quick-access place opens the same way (here: back to the start, then the place).
        controller->navigate(fixture->path());
        QTRY_VERIFY(!controller->left()->loading());
        QQuickItem *place = nullptr;
        QTRY_VERIFY([&] {
            for (auto *row : visualItems(item("sidebar"), "quickPlace"))
                if (row->property("entry").toMap().value("uri").toString() == uri("folder/deeper"))
                    place = row;
            return place != nullptr;
        }());
        hoverAt(probe, place, {0, 1});
        QTRY_COMPARE(controller->activePane()->uri(), uri("folder/deeper"));
        QVERIFY(QMetaObject::invokeMethod(probe, "release")); // dropped on the place itself
        QTRY_VERIFY(QFile::exists(fixture->path() + "/folder/deeper/sample.txt"));
        delete probe;
        // A cancelled drag goes back to where it started.
        root->setProperty("springOrigin", QVariantMap{{"tab", 0}, {"side", 0}, {"uri", uri("folder")}});
        root->setProperty("springMoved", true);
        QVERIFY(QMetaObject::invokeMethod(root.get(), "fileDragFinished", Q_ARG(QVariant, int(Qt::IgnoreAction))));
        QTRY_COMPARE(controller->activePane()->uri(), uri("folder"));
    }

    void keyboardNeverSavesColumns() {
        // Saving column widths is only ever a deliberate click; keys used to browse folders
        // (Enter, Backspace, Space) must never reach that button.
        auto *save = item("saveColumnWidthsButton");
        QVERIFY(save);
        QSignalSpy saved(left, SIGNAL(columnsSaved()));
        click(save);
        QCOMPARE(saved.count(), 1);
        root->setProperty("toastMessage", "");
        // Even if Tab once reached the header, clicking a row gives the keys back to the list.
        click(entry(uri("folder")));
        for (int i = 0; i < 40 && window->activeFocusItem() != save; ++i)
            QTest::keyClick(window, Qt::Key_Tab);
        for (int round = 0; round < 2; ++round) {
            click(entry(uri("folder")));
            QCOMPARE(controller->left()->selectedUris(), QStringList{uri("folder")});
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_COMPARE(controller->left()->uri(), uri("folder"));
            QTRY_VERIFY(!controller->left()->loading());
            QTest::keyClick(window, Qt::Key_Backspace);
            QTRY_COMPARE(controller->left()->uri(), nook::normalizeUri(fixture->path()));
            QTRY_VERIFY(!controller->left()->loading());
            QTRY_VERIFY(entry(uri("folder")));
        }
        QTest::keyClick(window, Qt::Key_Space);
        QTest::keyClick(window, Qt::Key_Space);
        QTest::qWait(50);
        QCOMPARE(saved.count(), 1);
        QVERIFY2(root->property("toastMessage").toString().isEmpty(), qPrintable(root->property("toastMessage").toString()));
    }

    void backspaceGoesUp() {
        const auto top = controller->left()->uri();
        controller->left()->navigate(uri("folder"));
        QTRY_VERIFY(!controller->left()->loading());
        QCOMPARE(controller->left()->uri(), uri("folder"));
        // Typing in a field: Backspace edits the text and must not navigate.
        auto *address = item("addressField");
        QVERIFY(address);
        address->forceActiveFocus();
        QTRY_VERIFY(address->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_End);
        QTest::keyClick(window, Qt::Key_Backspace);
        QTest::qWait(50);
        QCOMPARE(controller->left()->uri(), uri("folder"));
        QTest::keyClick(window, Qt::Key_Escape);
        // With the file area focused it goes up one level.
        click(item("emptyAreaPointer"));
        QTest::keyClick(window, Qt::Key_Backspace);
        QTRY_COMPARE(controller->left()->uri(), top);
    }

    void textContextMenuIsThemed_data() {
        QTest::addColumn<QString>("field");
        QTest::newRow("search") << "searchField";
        QTest::newRow("address") << "addressField";
    }

    void textContextMenuIsThemed() {
        QFETCH(QString, field);
        auto *address = item(field);
        QVERIFY(address);
        if (address->property("text").toString().isEmpty())
            address->setProperty("text", "nook"); // an empty field has nothing to select
        address->forceActiveFocus();
        QMetaObject::invokeMethod(address, "selectAll");
        click(address, Qt::RightButton);
        auto *menu = qobject_cast<QObject *>(address->findChild<QObject *>("textContextMenu"));
        QVERIFY(menu);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::qWait(100);
        checkPopupBounds(menu);
        // Opens beside the pointer, not somewhere else on screen.
        auto *frame = menu->property("contentItem").value<QQuickItem *>()->parentItem();
        const auto pointer = address->mapToScene({address->width() / 2, address->height() / 2});
        const auto rect = frame->mapRectToScene(frame->boundingRect());
        // (It may be pushed left to stay inside the window, but still covers the pointer.)
        QVERIFY2(pointer.x() >= rect.left() - 2 && pointer.x() <= rect.right() && qAbs(rect.top() - pointer.y()) < 40,
                 qPrintable(QString("menu at %1,%2; pointer %3,%4").arg(rect.left()).arg(rect.top()).arg(pointer.x()).arg(pointer.y())));
        // Right-clicking keeps the selection, so Copy is available.
        auto *copy = item("textMenuCopy");
        QVERIFY(copy);
        QVERIFY(copy->isEnabled());
        auto *selectAll = item("textMenuSelectAll");
        QVERIFY(selectAll);
        QCOMPARE(selectAll->property("text").toString(), QStringLiteral("全选"));
        click(selectAll);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QCOMPARE(address->property("selectedText").toString(), address->property("text").toString());
        QTest::keyClick(window, Qt::Key_Escape);
        if (field == "searchField")
            address->setProperty("text", "");
    }

    void staticHoverEligibility() {
        QVERIFY(!controller->preview()->hoverEligible(
            {{"fileUri", uri("folder")}, {"folder", true}, {"fileName", "folder"}, {"iconName", "folder"}}));
        QVERIFY(!controller->preview()->hoverEligible({{"fileUri", uri("movie.mp4")},
                                                       {"folder", false},
                                                       {"fileName", "movie.mp4"},
                                                       {"iconName", "video"}}));
        // MIME metadata must still exclude video disguised with a static extension.
        QVERIFY(!controller->preview()->hoverEligible({{"fileUri", uri("movie.txt")},
                                                       {"folder", false},
                                                       {"fileName", "movie.txt"},
                                                       {"mimeType", "video/mp4"}}));
    }

    void selectAllFrames() {
        if (qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP"))
            QSKIP("diagnostic only");
        settings->set("animations", true);
        settings->set("theme", qEnvironmentVariable("NOOK_FRAME_THEME", "light"));
        for (int i = 0; i < 8; ++i) {
            QFile file(fixture->path() + QStringLiteral("/frame-%1.txt").arg(i));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        controller->left()->refresh();
        QTRY_VERIFY(!controller->left()->loading());
        QTest::qWait(500);
        click(entry(uri("frame-0.txt")));
        QTest::qWait(400);
        const QString out = qEnvironmentVariable("NOOK_FRAME_DUMP");
        window->grabWindow().save(out + "/f-before.png");
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QElapsedTimer t; t.start();
        for (int i = 0; i < 12; ++i) {
            window->grabWindow().save(out + QStringLiteral("/f-%1-%2ms.png").arg(i, 2, 10, QChar('0')).arg(t.elapsed()));
            QTest::qWait(16);
        }
        settings->set("animations", false);
    }
    // Frames of the list motions (view morph, re-sort reflow, entering a folder) for a look.
    void motionFrames() {
        if (qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP"))
            QSKIP("diagnostic only");
        settings->set("animations", true);
        settings->set("theme", qEnvironmentVariable("NOOK_FRAME_THEME", "light"));
        for (int i = 0; i < 10; ++i) {
            QFile file(fixture->path() + QStringLiteral("/motion-%1.txt").arg(i));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QByteArray((i * 7919) % 10 * 1000, 'x'));
        }
        controller->left()->refresh();
        QTRY_VERIFY(!controller->left()->loading());
        QTest::qWait(600);
        const QString out = qEnvironmentVariable("NOOK_FRAME_DUMP");
        auto frames = [&](const QString &name, const std::function<void()> &act) {
            act();
            QElapsedTimer t;
            t.start();
            for (int i = 0; i < 10; ++i) {
                window->grabWindow().save(out + QStringLiteral("/%1-%2-%3ms.png").arg(name).arg(i, 2, 10, QChar('0')).arg(t.elapsed()));
                QTest::qWait(40);
            }
            QTest::qWait(500);
        };
        frames("morph-grid", [&] { controller->setGrid(true); });
        frames("morph-list", [&] { controller->setGrid(false); });
        frames("reflow", [&] { controller->left()->sortBy("size", true); });
        frames("preview-open", [&] { controller->preview()->open(uri("motion-3.txt")); });
        frames("preview-close", [&] { controller->preview()->close(); });
        frames("menu", [&] { click(entry(uri("motion-2.txt")), Qt::RightButton); });
        frames("menu-again", [&] { click(entry(uri("motion-6.txt")), Qt::RightButton); });
        QTest::keyClick(window, Qt::Key_Escape);
        frames("enter", [&] { controller->left()->navigate(uri("folder")); });
        settings->set("animations", false);
    }
    // Every settings page, for a look at the layout.
    void settingsShots() {
        if (qEnvironmentVariableIsEmpty("NOOK_FRAME_DUMP"))
            QSKIP("diagnostic only");
        const QString out = qEnvironmentVariable("NOOK_FRAME_DUMP");
        settings->set("theme", qEnvironmentVariable("NOOK_FRAME_THEME", "light"));
        auto *panel = object("settingsDialog");
        QVERIFY(panel);
        QMetaObject::invokeMethod(panel, "open");
        QTRY_VERIFY(panel->property("opened").toBool());
        for (int page = 0; page < 5; ++page) {
            panel->setProperty("category", page);
            QTest::qWait(250);
            window->grabWindow().save(out + QStringLiteral("/settings-%1.png").arg(page));
            auto *scroll = item("settingsScroll");
            auto *flick = scroll ? scroll->property("contentItem").value<QQuickItem *>() : nullptr;
            if (flick && flick->property("contentHeight").toReal() > flick->height() + 4) {
                flick->setProperty("contentY", flick->property("contentHeight").toReal() - flick->height());
                QTest::qWait(150);
                window->grabWindow().save(out + QStringLiteral("/settings-%1-end.png").arg(page));
            }
        }
        QMetaObject::invokeMethod(panel, "close");
    }
    void scrollbarDragKeepsGrab_data() {
        QTest::addColumn<bool>("searchMode");
        QTest::addColumn<bool>("gridMode");
        QTest::addColumn<bool>("grouped");
        QTest::addColumn<bool>("animations");
        for (bool searchMode : {false, true})
            for (bool gridMode : {false, true})
                for (bool grouped : {false, true}) {
                    if (searchMode && grouped)
                        continue; // Search results do not use grouped layouts.
                    for (bool animations : {false, true})
                        QTest::newRow(qPrintable(QString("%1-%2-%3-%4")
                            .arg(searchMode ? "search" : "folder", gridMode ? "grid" : "list",
                                 grouped ? "grouped" : "plain", animations ? "animated" : "instant")))
                            << searchMode << gridMode << grouped << animations;
                }
    }
    void scrollbarDragKeepsGrab() {
        QFETCH(bool, searchMode);
        QFETCH(bool, gridMode);
        QFETCH(bool, grouped);
        QFETCH(bool, animations);
        auto *model = searchMode ? controller->search()->model() : controller->left();
        QList<nook::Entry> rows;
        for (int i = 0; i < 500; ++i) {
            nook::Entry row;
            row.name = QStringLiteral("scroll-%1.txt").arg(i, 4, 10, QChar('0'));
            row.uri = uri(row.name);
            row.kind = "Text";
            row.icon = "document";
            rows.append(row);
        }
        controller->setGrid(gridMode);
        settings->set("animations", animations);
        if (searchMode) {
            item("searchField")->setProperty("text", "scroll");
            QTest::qWait(300); // Let the debounced query finish before feeding synthetic results.
            QTRY_VERIFY(!model->loading());
            QTRY_VERIFY(left->property("searchMode").toBool());
            QCOMPARE(left->property("directoryModel").value<DirectoryModel *>(), model);
        }
        model->replaceEntries(rows);
        if (grouped)
            model->groups()->setMode("type");
        auto *view = item(grouped ? "groupedFileList" : gridMode ? "fileGrid" : "fileList");
        QVERIFY(view);
        QTRY_VERIFY(view->isVisible() && view->isEnabled());
        QTRY_VERIFY(view->property("contentHeight").toReal() > view->height() * 3);
        // Resolve the attached control, not a row or the selection overlay over the view.
        QQmlExpression expression(qmlContext(view), view, "ScrollBar.vertical");
        auto *bar = qobject_cast<QQuickItem *>(expression.evaluate().value<QObject *>());
        QVERIFY2(bar, qPrintable(expression.error().toString()));
        QTRY_VERIFY(bar->isVisible() && bar->width() > 0);
        QTest::qWait(300); // Finish the hover-width animation before choosing a thumb point.
        auto *thumb = bar->property("contentItem").value<QQuickItem *>();
        QVERIFY(thumb);
        QPoint start = thumb->mapToScene({thumb->width() / 2, thumb->height() / 2}).toPoint();
        QTest::mouseMove(window, start);
        QTest::qWait(200);
        start = thumb->mapToScene({thumb->width() / 2, thumb->height() / 2}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        QVERIFY(bar->property("pressed").toBool());
        const QPoint end(start.x(), bar->mapToScene({bar->width() / 2, bar->height() - thumb->height() / 2 - 3}).toPoint().y());
        for (int step = 1; step <= 30; ++step) {
            QTest::mouseMove(window, start + (end - start) * step / 30, 20);
            if (!bar->property("pressed").toBool())
                qWarning() << "scrollbar grab lost to" << window->mouseGrabberItem()
                           << "view dragging" << view->property("dragging")
                           << "bar position" << bar->property("position");
            QVERIFY2(bar->property("pressed").toBool(), qPrintable(QString("Scrollbar lost pointer grab at step %1/30").arg(step)));
            QVERIFY(!item("selectionBand")->isVisible());
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
        QVERIFY(!bar->property("pressed").toBool());
        QVERIFY(view->property("interactive").toBool());
        QVERIFY(bar->property("position").toReal() > 0.85);
        QVERIFY(view->property("contentY").toReal() > view->height());
        // The same gesture must still work in reverse after the first release.
        start = thumb->mapToScene({thumb->width() / 2, thumb->height() / 2}).toPoint();
        const QPoint top(start.x(), bar->mapToScene({bar->width() / 2, thumb->height() / 2 + 3}).toPoint().y());
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        for (int step = 1; step <= 30; ++step) {
            QTest::mouseMove(window, start + (top - start) * step / 30, 20);
            QVERIFY(bar->property("pressed").toBool());
        }
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, top);
        QVERIFY(!bar->property("pressed").toBool());
        QVERIFY(view->property("interactive").toBool());
        QVERIFY(bar->property("position").toReal() < 0.05);
        QCOMPARE(model->selectedCount(), 0);
    }
    void rubberBandSelection() {
        auto *list = item("fileList");
        QVERIFY(list);
        const QPoint start = list->mapToScene({300, list->height() - 40}).toPoint();
        const QPoint end = list->mapToScene({140, 8}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        for (int i = 1; i <= 10; ++i)
            QTest::mouseMove(window, start + (end - start) * i / 10);
        QTRY_VERIFY(item("selectionBand") && item("selectionBand")->isVisible());
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_COMPARE(controller->left()->selectedCount(), 2);
        QVERIFY(!item("selectionBand")->isVisible());
        // A band that only reaches the second row selects just that row.
        const QPoint second = list->mapToScene({140, 43 + 20}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        for (int i = 1; i <= 10; ++i)
            QTest::mouseMove(window, start + (second - start) * i / 10);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, second);
        QTRY_COMPARE(controller->left()->selectedCount(), 1);
        QCOMPARE(controller->left()->selectedUris(), QStringList{uri("sample.txt")});
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, start);
        QTRY_COMPARE(controller->left()->selectedCount(), 0);
    }
    void undoHoveredRowLeavesNoResidue_data() {
        QTest::addColumn<bool>("grid");
        QTest::addColumn<bool>("animations");
        QTest::addColumn<bool>("openTip");
        for (bool grid : {false, true})
            for (bool animations : {false, true})
                for (bool openTip : {false, true})
                    QTest::newRow(qPrintable(QString("%1-%2-%3").arg(grid ? "grid" : "list", animations ? "animated" : "instant", openTip ? "opened" : "pending")))
                        << grid << animations << openTip;
    }
    void undoHoveredRowLeavesNoResidue() {
        QFETCH(bool, grid);
        QFETCH(bool, animations);
        QFETCH(bool, openTip);
        settings->set("animations", animations);
        controller->setGrid(grid);
        operations->run("touch", {}, uri(""), "hover-undo.txt");
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(entry(uri("hover-undo.txt")));
        QTest::qWait(350);
        QPointer<QQuickItem> removedRow = entry(uri("hover-undo.txt"));
        click(removedRow);
        const auto pointer = removedRow->mapToScene({80, removedRow->height() / 2}).toPoint();
        QTest::mouseMove(window, pointer);
        auto *tip = removedRow->findChild<QObject *>("fileEntryToolTip");
        QVERIFY(tip);
        QPointer<QObject> removedTip = tip;
        if (openTip)
            QTRY_VERIFY_WITH_TIMEOUT(tip->property("opened").toBool(), 2500);
        else
            QVERIFY(!tip->property("opened").toBool());
        QCOMPARE(root->property("hoveredEntry").toMap().value("fileUri").toString(), uri("hover-undo.txt"));

        // Leave the cursor on the disappearing file throughout undo and its remove animation.
        operations->undo();
        QTRY_VERIFY(!operations->busy());
        QTRY_COMPARE(controller->left()->count(), 2);
        QVERIFY(!removedRow || !removedRow->property("live").toBool());
        QVERIFY(!removedTip || !removedTip->property("visible").toBool());
        QTest::qWait(400); // No mouse movement: retirement must cancel hover itself.
        QTest::mouseMove(window, pointer + QPoint(1, 0));
        QTest::qWait(1100); // Past the tooltip delay; moving over an old row cannot resurrect it.
        QVERIFY(!QFile::exists(fixture->path() + "/hover-undo.txt"));
        QVERIFY(!removedTip || !removedTip->property("visible").toBool());
        QVERIFY(root->property("hoveredEntry").toMap().value("fileUri").toString() != uri("hover-undo.txt"));
        // A pooled or transition-retained delegate must not be an interactive ghost row.
        QVERIFY(!removedRow || !removedRow->isVisible() || !removedRow->isEnabled() ||
                removedRow->property("fileUri").toString() != uri("hover-undo.txt"));
        for (auto *highlight : visualItems(left, "selectionHighlight"))
            QVERIFY(!highlight->property("shown").toBool());
        if (removedRow) {
            auto *spotlight = findVisual(removedRow, "fileEntrySpotlight");
            QVERIFY(spotlight && !spotlight->isVisible() && !spotlight->property("active").toBool());
        }

        // Reuse must restore normal input/hover rather than leaving future rows disabled.
        operations->run("touch", {}, uri(""), "hover-reused.txt");
        QTRY_VERIFY(!operations->busy());
        QTRY_VERIFY(entry(uri("hover-reused.txt")));
        QTest::qWait(350);
        auto *reused = entry(uri("hover-reused.txt"));
        QVERIFY(reused->isEnabled());
        click(reused);
        QTest::mouseMove(window, reused->mapToScene({80, reused->height() / 2}).toPoint());
        auto *reusedTip = reused->findChild<QObject *>("fileEntryToolTip");
        QVERIFY(reusedTip);
        QTRY_VERIFY_WITH_TIMEOUT(reusedTip->property("opened").toBool(), 2500);
        settings->set("animations", false);
    }
    void rowTransitionsSettle() {
        // With motion on, in-place refreshes animate rows in and out; pooled delegates must
        // never be left faded or shrunk once the transitions finish.
        settings->set("animations", true);
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 6; ++i) {
                QFile file(fixture->path() + QStringLiteral("/row-%1-%2.txt").arg(round).arg(i));
                QVERIFY(file.open(QIODevice::WriteOnly));
            }
            if (round > 0)
                for (int i = 0; i < 6; i += 2)
                    QVERIFY(QFile::remove(fixture->path() + QStringLiteral("/row-%1-%2.txt").arg(round - 1).arg(i)));
            controller->left()->refresh();
            QTRY_VERIFY(!controller->left()->loading());
            QTest::qWait(450);
        }
        QCOMPARE(controller->left()->count(), 2 + 6 + 3 + 3);
        auto *list = item("fileList");
        QVERIFY(list);
        int checked = 0;
        for (int i = 0; i < controller->left()->count(); ++i) {
            QQuickItem *row = nullptr;
            QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, row), Q_ARG(int, i)));
            if (!row)
                continue; // outside the instantiated window
            ++checked;
            QVERIFY2(qFuzzyCompare(row->opacity(), 1.0), qPrintable(row->property("fileName").toString()));
            QCOMPARE(row->scale(), 1.0);
        }
        QVERIFY(checked >= 10);
        settings->set("animations", false);
    }
    void sidebarDragPersistsQuickOrder() {
        for (const auto &name : {"folder/alpha", "folder/beta"})
            QVERIFY(QDir().mkdir(fixture->path() + "/" + name));
        const QStringList quick{uri("folder/alpha"), uri("folder/beta")};
        settings->set("quickAccess", quick);
        // Put the test targets at the top irrespective of the user's standard folders.
        settings->set("quickAccessOrder", quick);
        auto *sidebar = item("sidebar");
        QVERIFY(sidebar);
        auto quickRow = [&](const QString &fileUri) -> QQuickItem * {
            for (auto *row : visualItems(sidebar, "quickPlace"))
                if (row->property("entry").toMap().value("uri").toString() == fileUri)
                    return row;
            return nullptr;
        };
        QTRY_VERIFY(quickRow(quick[0]) && quickRow(quick[1]));
        // Wait for read-only disk discovery, without mounting or activating any disk.
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());
        const auto disks = placeUris(controller->places(), true);
        QVERIFY(!disks.isEmpty());
        QCOMPARE(visualItems(sidebar, "diskPlace").size(), disks.size());
        for (auto *row : visualItems(sidebar, "quickPlace"))
            QVERIFY(!row->property("entry").toMap().value("disk").toBool());
        for (auto *row : visualItems(sidebar, "diskPlace"))
            QVERIFY(row->property("entry").toMap().value("disk").toBool());
        auto *source = quickRow(quick[1]);
        auto *target = quickRow(quick[0]);
        const auto start = source->mapToScene({source->width() / 2, source->height() / 2}).toPoint();
        const auto end = target->mapToScene({target->width() / 2, target->height() / 2}).toPoint();
        QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
        for (int step = 1; step <= 8; ++step)
            QTest::mouseMove(window, start + (end - start) * step / 8, 25);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_VERIFY(settings->values().value("quickAccessOrder").toStringList().indexOf(quick[1]) <
                    settings->values().value("quickAccessOrder").toStringList().indexOf(quick[0]));
        const auto order = placeUris(controller->places(), false);
        QCOMPARE(order.mid(0, 2), (QStringList{quick[1], quick[0]}));
        QCOMPARE(settings->values().value("quickAccess").toStringList(), quick);
        // Reordering refreshes places and starts asynchronous, read-only disk discovery again.
        QTRY_COMPARE(placeUris(controller->places(), true), disks);
        AppSettings reloaded;
        QCOMPARE(reloaded.values().value("quickAccessOrder").toStringList(), order);
        controller->refreshPlaces();
        QTRY_VERIFY(controller->findChildren<QProcess *>().isEmpty());
        QCOMPARE(placeUris(controller->places(), false), order);
        QCOMPARE(placeUris(controller->places(), true), disks);
    }

    void thumbnailFallbacks() {
        QFile malformed(fixture->path() + "/malformed.png");
        QVERIFY(malformed.open(QIODevice::WriteOnly));
        malformed.write("not a PNG\n");
        malformed.close();
        QImage transparent(32, 32, QImage::Format_ARGB32);
        transparent.fill(Qt::transparent);
        QVERIFY(transparent.save(fixture->path() + "/transparent.png"));
        controller->left()->refresh();
        QTRY_VERIFY(!controller->left()->loading());
        QTRY_COMPARE(controller->left()->count(), 4);
        controller->setGrid(true);
        QTRY_VERIFY(entry(uri("malformed.png")) && entry(uri("transparent.png")));
        for (const auto &name : {"malformed.png", "transparent.png"}) {
            auto *row = entry(uri(name));
            auto *fallback = findVisual(row, "gridFallbackIcon");
            auto *thumbnail = findVisual(row, "gridThumbnail");
            QVERIFY(fallback && thumbnail);
            QTRY_VERIFY(fallback->isVisible());
            QVERIFY(fallback->width() > 0 && fallback->height() > 0);
            QVERIFY(fallback->opacity() > 0);
            QVERIFY(!thumbnail->property("source").toUrl().isEmpty());
            // QtQuick Image.Loading == 2. Either decoded image or provider failure is allowed.
            QTRY_VERIFY_WITH_TIMEOUT(thumbnail->property("status").toInt() != 2, 15000);
            QVERIFY(fallback->isVisible());
        }
    }
};

int main(int argc, char **argv) {
    // Must precede QGuiApplication/QSettings: never read or overwrite personal preferences.
    QTemporaryDir env(QString(NOOK_BINARY_DIR) + "/followup-env-XXXXXX");
    if (!env.isValid())
        return 1;
    qputenv("XDG_CONFIG_HOME", QFile::encodeName(env.path() + "/config"));
    qputenv("XDG_DATA_HOME", QFile::encodeName(env.path() + "/data"));
    qputenv("XDG_CACHE_HOME", QFile::encodeName(env.path() + "/cache"));
    qputenv("GIO_USE_VFS", "local");
    // Do not inherit a portal platform theme that starts desktop services in the test session.
    if (qEnvironmentVariableIsEmpty("NOOK_REAL_THEME")) qputenv("QT_QPA_PLATFORMTHEME", "generic");
    QGuiApplication app(argc, argv);
    app.setApplicationName("nook-followup-UI-test");
    FollowupUiTest test;
    const int result = QTest::qExec(&test, argc, argv);
    QThreadPool::globalInstance()->waitForDone();
    return result;
}
#include "followup_ui_test.moc"
