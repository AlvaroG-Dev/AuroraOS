// El selector de Aurora para las apps Qt que se niegan a usar el del escritorio
// (QFileDialog::DontUseNativeDialog, subclases de QFileDialog...). Las demás ya llegan por
// el plugin xdgdesktopportal de Qt. Un filtro de eventos ve cómo se va a enseñar el diálogo
// de Qt: no se enseña, se pregunta con el selector y se acepta el diálogo con la respuesta,
// así que la app recibe sus señales de siempre. Lo que la app añadió al diálogo sale después
// en una ventana. Vale para Qt5 y Qt6.
#pragma once
#include <QApplication>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QGridLayout>
#include <QLineEdit>
#include <QListView>
#include <QPointer>
#include <QProcess>
#include <QVBoxLayout>

class AuroraFileDialogs : public QObject {
public:
  static void install() {
    if (qobject_cast<QApplication *>(QCoreApplication::instance()))
      qApp->installEventFilter(new AuroraFileDialogs(qApp));
  }

protected:
  bool eventFilter(QObject *o, QEvent *e) override {
    if (e->type() == QEvent::Show && o->isWidgetType() && o->inherits("QFileDialog")) {
      auto *d = static_cast<QFileDialog *>(o);
      // Con WA_DontShowOnScreen ya lo está atendiendo el escritorio.
      if (d->isWindow() && !d->testAttribute(Qt::WA_DontShowOnScreen) && !d->property("aurora-qt").toBool() && local(d)) {
        d->setAttribute(Qt::WA_DontShowOnScreen, true);
        ask(d);
      }
    }
    return QObject::eventFilter(o, e);
  }

private:
  explicit AuroraFileDialogs(QObject *p) : QObject(p) {}

  static bool local(QFileDialog *d) { return d->directoryUrl().isLocalFile() || d->directoryUrl().isEmpty(); }

  static void put(QByteArray &r, const char *k, const QString &v) {
    if (!v.isEmpty())
      r += QByteArray(k) + '=' + v.toUtf8().replace('\0', "") + '\0';
  }

  static void finish(QFileDialog *d, bool shown) { // deja de estar escondido
    d->setAttribute(Qt::WA_DontShowOnScreen, false);
    if (shown) { // sin selector: el de Qt
      d->setProperty("aurora-qt", true);
      d->hide();
      d->show();
      d->setProperty("aurora-qt", QVariant());
    }
  }

  void ask(QFileDialog *d) {
    const bool save = d->acceptMode() == QFileDialog::AcceptSave;
    const bool dir = d->fileMode() == QFileDialog::Directory || d->testOption(QFileDialog::ShowDirsOnly);
    const QStringList filters = d->nameFilters();
    const QStringList sel = d->selectedFiles();
    QByteArray r;
    put(r, "title", d->windowTitle());
    if (d->testAttribute(Qt::WA_WState_Created) && !d->labelText(QFileDialog::Accept).isEmpty())
      put(r, "accept", QString(d->labelText(QFileDialog::Accept)).remove(QLatin1Char('&')));
    put(r, dir ? "folder" : save ? "save" : "abrir", QStringLiteral("1"));
    if (d->fileMode() == QFileDialog::ExistingFiles)
      put(r, "multi", QStringLiteral("1"));
    put(r, "dir", d->directory().absolutePath());
    if (save && !dir && !sel.isEmpty() && !QFileInfo(sel.first()).isDir())
      put(r, "name", QFileInfo(sel.first()).fileName());
    for (const QString &f : filters) { // "Texto (*.txt *.md)"
      const int a = f.lastIndexOf(QLatin1Char('(')), b = f.lastIndexOf(QLatin1Char(')'));
      QString g = a >= 0 && b > a ? f.mid(a + 1, b - a - 1).simplified() : f.simplified();
      g.replace(QLatin1Char(' '), QLatin1Char(';'));
      if (!dir)
        put(r, "filter", (a > 0 ? f.left(a).trimmed() : f) + QChar(0x1f) + g);
    }
    if (!dir && filters.contains(d->selectedNameFilter()))
      put(r, "current", QString::number(filters.indexOf(d->selectedNameFilter())));
    QWidget *pw = d->parentWidget() ? d->parentWidget()->window() : QApplication::activeWindow();
    if (pw && pw != d && QGuiApplication::platformName() == QLatin1String("xcb"))
      put(r, "parent", QStringLiteral("x11:") + QString::number(qulonglong(pw->winId()), 16));

    auto *p = new QProcess(d);
    p->setStandardErrorFile(QProcess::nullDevice());
    QPointer<QFileDialog> dp(d);
    auto end = [this, dp, p, filters, dir](int code) {
      const QList<QByteArray> ans = p->readAllStandardOutput().split('\0');
      p->disconnect();
      p->deleteLater();
      if (!dp || !dp->isVisible())
        return;
      if (code == 1)
        reject(dp);
      else if (code)
        finish(dp, true);
      else
        accept(dp, ans, filters, dir);
    };
    QObject::connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), d,
                     [end](int c, QProcess::ExitStatus s) { end(s == QProcess::NormalExit ? c : 2); });
    QObject::connect(p, &QProcess::errorOccurred, d, [end](QProcess::ProcessError e) {
      if (e == QProcess::FailedToStart)
        end(2);
    });
    // Si la app lo cierra por su cuenta, el selector también se va.
    QObject::connect(d, &QDialog::finished, p, [p, dp]() {
      if (dp)
        dp->setAttribute(Qt::WA_DontShowOnScreen, false);
      p->kill();
    });
    const QByteArray exe = qgetenv("AURORA_PORTAL");
    p->start(exe.isEmpty() ? QStringLiteral("/usr/libexec/aurora-portal") : QString::fromLocal8Bit(exe), {QStringLiteral("--selector")});
    p->write(r);
    p->closeWriteChannel();
  }

  static void reject(QFileDialog *d) {
    static_cast<QDialog *>(d)->reject();
    d->setAttribute(Qt::WA_DontShowOnScreen, false);
  }

  void accept(QPointer<QFileDialog> d, const QList<QByteArray> &ans, const QStringList &filters, bool dir) {
    QStringList files;
    for (const QByteArray &a : ans)
      if (a.startsWith("file="))
        files << QString::fromUtf8(a.mid(5));
      else if (a.startsWith("filter=") && a.mid(7).toInt() < filters.size())
        d->selectNameFilter(filters.at(a.mid(7).toInt()));
    if (files.isEmpty())
      return reject(d);
    d->setDirectory(dir ? files.first() : QFileInfo(files.first()).absolutePath());
    // Como si se hubiera tecleado: vale también para lo que aún no existe.
    if (auto *v = d->findChild<QListView *>(QStringLiteral("listView")))
      v->clearSelection();
    if (auto *l = d->findChild<QLineEdit *>(QStringLiteral("fileNameEdit")))
      l->setText(files.size() == 1 ? files.first() : QLatin1Char('"') + files.join(QStringLiteral("\" \"")) + QLatin1Char('"'));
    if (!options(d))
      return d ? reject(d) : void();
    const bool had = d->testOption(QFileDialog::DontConfirmOverwrite);
    d->setOption(QFileDialog::DontConfirmOverwrite, true); // ya lo preguntó el selector
    static_cast<QDialog *>(d.data())->accept();
    if (!d)
      return;
    d->setOption(QFileDialog::DontConfirmOverwrite, had);
    if (d->isVisible())
      ask(d); // la app no lo acepta: se vuelve a preguntar
    else
      d->setAttribute(Qt::WA_DontShowOnScreen, false);
  }

  // Lo que la app metió en la rejilla del diálogo, comparada con la de un QFileDialog limpio.
  bool options(QPointer<QFileDialog> d) {
    auto *g = qobject_cast<QGridLayout *>(d->layout());
    if (!g)
      return true;
    static int base = -1;
    if (base < 0) {
      QFileDialog plain(nullptr, Qt::Widget);
      plain.setOption(QFileDialog::DontUseNativeDialog, true);
      base = plain.layout() ? plain.layout()->count() : 0;
    }
    struct Item { QLayoutItem *i; int r, c, rs, cs; };
    QVector<Item> extra;
    while (g->count() > base) { // lo añadido va detrás
      Item x;
      g->getItemPosition(base, &x.r, &x.c, &x.rs, &x.cs);
      x.i = g->takeAt(base);
      extra << x;
    }
    if (extra.isEmpty())
      return true;
    QDialog o(d->parentWidget());
    o.setWindowTitle(d->windowTitle());
    auto *v = new QVBoxLayout(&o);
    auto *in = new QGridLayout;
    v->addLayout(in);
    auto add = [](QGridLayout *to, const Item &x) {
      if (x.i->layout())
        to->addLayout(x.i->layout(), x.r, x.c, x.rs, x.cs);
      else if (x.i->widget())
        to->addWidget(x.i->widget(), x.r, x.c, x.rs, x.cs);
    };
    bool any = false;
    for (const Item &x : extra) {
      any |= x.i->layout() || (x.i->widget() && !x.i->widget()->isHidden());
      add(in, x);
    }
    auto *b = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &o);
    v->addWidget(b);
    connect(b, &QDialogButtonBox::accepted, &o, &QDialog::accept);
    connect(b, &QDialogButtonBox::rejected, &o, &QDialog::reject);
    const bool ok = !any || o.exec() == QDialog::Accepted;
    for (const Item &x : extra) { // de vuelta: la app puede leerlo después
      if (!d)
        break;
      if (x.i->layout()) {
        in->removeItem(x.i);
        x.i->layout()->setParent(nullptr);
      }
      add(g, x);
    }
    return ok && d;
  }
};
