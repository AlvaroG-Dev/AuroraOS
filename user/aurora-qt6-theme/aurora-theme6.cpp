// Tema de plataforma de Qt6 para Aurora: el de Qt que habla con el escritorio
// (xdgdesktopportal), más el selector de Aurora en las apps que piden el diálogo propio de
// Qt (ver ../aurora-qt-theme/aurora-filedialog.h). Responde a la misma clave.
#include "../aurora-qt-theme/aurora-filedialog.h"
#include <QPluginLoader>
#include <QTimer>
#include <qpa/qplatformtheme.h>
#include <qpa/qplatformthemeplugin.h>

class AuroraTheme6Plugin : public QPlatformThemePlugin {
  Q_OBJECT
  Q_PLUGIN_METADATA(IID QPlatformThemeFactoryInterface_iid FILE "aurora6.json")
public:
  QPlatformTheme *create(const QString &key, const QStringList &args) override {
    if (key.compare(QLatin1String("xdgdesktopportal"), Qt::CaseInsensitive))
      return nullptr;
    QTimer::singleShot(0, [] { AuroraFileDialogs::install(); });
    for (const QString &dir : QCoreApplication::libraryPaths()) {
      QPluginLoader l(dir + QStringLiteral("/platformthemes/libqxdgdesktopportal.so"));
      if (auto *f = qobject_cast<QPlatformThemePlugin *>(l.instance()))
        return f->create(key, args);
    }
    return nullptr;
  }
};

#include "aurora-theme6.moc"
