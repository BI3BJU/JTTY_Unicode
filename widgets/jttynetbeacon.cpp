#include "jttynetbeacon.h"

#include <QTcpSocket>
#include <QTimer>
#include <QDateTime>
#include <QDate>
#include <QTime>
#include <QStringList>
#include <QByteArray>
#include <QDebug>
#include <QtMath>
#include <cmath>

namespace {

const QStringList kAprsServers = {
  QStringLiteral("rotate.aprs2.net"),
  QStringLiteral("euro.aprs2.net"),
  QStringLiteral("noam.aprs2.net"),
  QStringLiteral("asia.aprs2.net"),
  QStringLiteral("china.aprs2.net"),
};

QString aprsPasscode(const QString &call)
{
  QString base = call.trimmed().toUpper();
  const int dash = base.indexOf('-');
  if (dash >= 0) base = base.left(dash);
  QByteArray b = base.toLatin1();
  if (b.size() % 2) b.append('\0');
  int hash = 0x73E2;
  for (int i = 0; i < b.size(); i += 2) {
    hash ^= (static_cast<unsigned char>(b.at(i)) << 8);
    hash ^= static_cast<unsigned char>(b.at(i + 1));
  }
  return QString::number(hash & 0x7FFF);
}

bool isDigits(const QString &s)
{
  if (s.isEmpty()) return false;
  for (const QChar c : s) {
    if (!c.isDigit()) return false;
  }
  return true;
}

QString formatAprsPart(double value, int degWidth, QChar pos, QChar neg)
{
  const QChar hemi = value < 0.0 ? neg : pos;
  const double a = qAbs(value);
  const qint64 hundredths = qRound64(a * 6000.0);
  const int deg = static_cast<int>(hundredths / 6000);
  const int rem = static_cast<int>(hundredths % 6000);
  const int minutes = rem / 100;
  const int frac = rem % 100;
  return QString("%1%2.%3%4")
      .arg(deg, degWidth, 10, QChar('0'))
      .arg(minutes, 2, 10, QChar('0'))
      .arg(frac, 2, 10, QChar('0'))
      .arg(hemi);
}

bool formatAprsPosition(double lat, double lon, QString &out)
{
  if (!std::isfinite(lat) || !std::isfinite(lon) || lat < -90.0 || lat > 90.0 ||
      lon < -180.0 || lon > 180.0) {
    return false;
  }
  out = formatAprsPart(lat, 2, QChar('N'), QChar('S')) + "/" +
        formatAprsPart(lon, 3, QChar('E'), QChar('W'));
  return out.size() == 18;
}

bool parseAprsPart(const QString &part, int degWidth, QChar pos, QChar neg,
                   double maxDeg, double &value)
{
  if (part.size() != degWidth + 6) return false;
  const int dot = degWidth + 2;
  if (part.at(dot) != '.') return false;
  const QString degS = part.left(degWidth);
  const QString minS = part.mid(degWidth, 2);
  const QString fracS = part.mid(dot + 1, 2);
  if (!isDigits(degS) || !isDigits(minS) || !isDigits(fracS)) return false;
  const QChar hemi = part.at(degWidth + 5);
  if (hemi != pos && hemi != neg) return false;
  const int deg = degS.toInt();
  const double minutes = minS.toInt() + fracS.toInt() / 100.0;
  if (minutes >= 60.0 || deg > maxDeg) return false;
  double v = deg + minutes / 60.0;
  if (v > maxDeg) return false;
  if (hemi == neg) v = -v;
  value = v;
  return true;
}

bool parseAprsPosition(const QString &s, double &lat, double &lon)
{
  if (s.size() != 18 || s.at(8) != '/') return false;
  return parseAprsPart(s.left(8), 2, QChar('N'), QChar('S'), 90.0, lat) &&
         parseAprsPart(s.mid(9), 3, QChar('E'), QChar('W'), 180.0, lon);
}

double haversineKm(double lat1, double lon1, double lat2, double lon2)
{
  const double r = 6371.0;
  const double p1 = qDegreesToRadians(lat1);
  const double p2 = qDegreesToRadians(lat2);
  const double dp = qDegreesToRadians(lat2 - lat1);
  const double dl = qDegreesToRadians(lon2 - lon1);
  const double a = qSin(dp / 2.0) * qSin(dp / 2.0) +
                   qCos(p1) * qCos(p2) * qSin(dl / 2.0) * qSin(dl / 2.0);
  return 2.0 * r * qAsin(qMin(1.0, qSqrt(a)));
}

bool parseAprsTime(const QString &ts, QDateTime &whenUtc)
{
  if (ts.size() != 7 || (ts.at(6) != 'z' && ts.at(6) != 'Z')) return false;
  if (!isDigits(ts.left(6))) return false;
  const int day = ts.mid(0, 2).toInt();
  const int hour = ts.mid(2, 2).toInt();
  const int minute = ts.mid(4, 2).toInt();
  if (day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;

  const QDateTime now = QDateTime::currentDateTimeUtc();
  const QDate nowDate = now.date();
  int y = nowDate.year();
  int m = nowDate.month();
  if (day > nowDate.day()) {
    --m;
    if (m < 1) { m = 12; --y; }
  }
  QDate d(y, m, day);
  if (!d.isValid()) return false;
  QDateTime dt(d, QTime(hour, minute), Qt::UTC);
  if (!dt.isValid()) return false;
  if (dt > now.addMonths(6)) dt = dt.addYears(-1);
  whenUtc = dt;
  return true;
}

bool parseNetComment(const QString &comment, int &freqKhz, bool &hasOffset, int &offsetHz)
{
  if (comment.isEmpty() || comment.size() > 43) return false;
  if (comment.contains(' ') || comment.contains('\t')) return false;
  if (!comment.startsWith('[') || !comment.endsWith(']')) return false;
  const int close1 = comment.indexOf(']', 1);
  if (close1 < 2 || close1 + 1 >= comment.size() || comment.at(close1 + 1) != '[') return false;
  const QString mode = comment.mid(1, close1 - 1);
  const QString params = comment.mid(close1 + 2, comment.size() - close1 - 3);
  if (mode != QStringLiteral("JTTY_Unicode")) return false;
  if (params.contains('[') || params.contains(']')) return false;
  const QStringList fields = params.split('_');
  if (fields.size() != 2) return false;
  if (fields.at(0).size() != 6 || !isDigits(fields.at(0))) return false;
  const int khz = fields.at(0).toInt();
  if (khz < 3000 || khz > 30000) return false;
  if (fields.at(1).isEmpty()) {
    hasOffset = false;
    offsetHz = 0;
  } else {
    if (fields.at(1).size() != 4 || !isDigits(fields.at(1))) return false;
    const int off = fields.at(1).toInt();
    if (off < 300 || off > 3000) return false;
    hasOffset = true;
    offsetHz = off;
  }
  freqKhz = khz;
  return true;
}

QString buildAprsPacket(const JttyNetBeacon::Config &cfg, const QDateTime &nowUtc)
{
  QString pos;
  if (!formatAprsPosition(cfg.lat, cfg.lon, pos)) return QString();
  const QString ts = nowUtc.toString(QStringLiteral("ddHHmm'z'"));
  const QString freq6 = QString("%1").arg(cfg.freqKhz, 6, 10, QChar('0'));
  const QString off4 = cfg.hasOffset ? QString("%1").arg(cfg.offsetHz, 4, 10, QChar('0')) : QString();
  const QString param = freq6 + "_" + off4;
  const QString comment = QString("[JTTY_Unicode][%1]").arg(param);
  if (comment.size() > 43) return QString();
  const QString body = "/" + ts + pos + "|" + comment;
  return cfg.callsign.trimmed() + ">APRS,TCPIP*:" + body;
}

} // namespace

JttyNetBeacon::JttyNetBeacon(QObject *parent)
  : QObject(parent)
{
  m_socket = new QTcpSocket(this);
  m_retryTimer = new QTimer(this);
  m_retryTimer->setSingleShot(true);
  m_connectTimer = new QTimer(this);
  m_connectTimer->setSingleShot(true);
  m_loginTimer = new QTimer(this);
  m_loginTimer->setSingleShot(true);

  connect(m_socket, &QTcpSocket::connected, this, &JttyNetBeacon::onConnected);
  connect(m_socket, &QTcpSocket::readyRead, this, &JttyNetBeacon::onReadyRead);
  connect(m_socket, &QTcpSocket::disconnected, this, &JttyNetBeacon::onDisconnected);
  connect(m_socket, &QAbstractSocket::errorOccurred, this, &JttyNetBeacon::onSocketError);
  connect(m_retryTimer, &QTimer::timeout, this, &JttyNetBeacon::onRetryTimeout);
  connect(m_connectTimer, &QTimer::timeout, this, &JttyNetBeacon::onConnectTimeout);
  connect(m_loginTimer, &QTimer::timeout, this, &JttyNetBeacon::onLoginTimeout);
}

void JttyNetBeacon::setPanelActive(bool active)
{
  m_panelActive = active;
  if (!active) {
    stopConnection();
    return;
  }
  if (shouldRun()) {
    connectNextServer();
  } else {
    stopConnection();
  }
}

void JttyNetBeacon::setConfig(const Config &cfg)
{
  m_config = cfg;
  if (!m_panelActive) return;
  if (!shouldRun()) {
    stopConnection();
    return;
  }
  // Configuration changes (callsign, position, radius, send/receive flags)
  // are applied by reconnecting with fresh login/filter state.
  m_pendingSend = false;
  connectNextServer();
}

bool JttyNetBeacon::shouldRun() const
{
  return m_panelActive && (m_config.sendEnabled || m_config.receiveEnabled) &&
         !m_config.callsign.trimmed().isEmpty() && m_config.hasPosition;
}

void JttyNetBeacon::stopConnection()
{
  m_ignoreSignals = true;
  if (m_retryTimer) m_retryTimer->stop();
  if (m_connectTimer) m_connectTimer->stop();
  if (m_loginTimer) m_loginTimer->stop();
  m_loggedIn = false;
  m_filterSent = false;
  m_pendingSend = false;
  m_rxBuffer.clear();
  if (m_socket) {
    m_socket->abort();
  }
}

void JttyNetBeacon::connectNextServer()
{
  if (!shouldRun()) {
    stopConnection();
    return;
  }
  m_ignoreSignals = true;
  if (m_retryTimer) m_retryTimer->stop();
  if (m_connectTimer) m_connectTimer->stop();
  if (m_loginTimer) m_loginTimer->stop();
  m_loggedIn = false;
  m_filterSent = false;
  m_rxBuffer.clear();
  if (m_socket) m_socket->abort();
  const QString server = kAprsServers.at(m_serverIndex % kAprsServers.size());
  qDebug() << "JTTY network beacon: connecting to" << server;
  m_connectTimer->start(10000);
  m_socket->connectToHost(server, 14580);
}

void JttyNetBeacon::scheduleRetry()
{
  if (!shouldRun()) return;
  if (m_retryTimer->isActive()) return;
  m_loggedIn = false;
  m_filterSent = false;
  if (m_connectTimer) m_connectTimer->stop();
  if (m_loginTimer) m_loginTimer->stop();
  m_serverIndex = (m_serverIndex + 1) % kAprsServers.size();
  m_retryTimer->start(5000);
}

void JttyNetBeacon::onConnected()
{
  m_ignoreSignals = false;
  if (!shouldRun()) {
    stopConnection();
    return;
  }
  m_connectTimer->stop();
  sendLogin();
  m_loginTimer->start(3000);
}

void JttyNetBeacon::onConnectTimeout()
{
  if (!shouldRun()) return;
  if (m_socket->state() != QAbstractSocket::ConnectedState) {
    m_ignoreSignals = true;
    m_socket->abort();
    m_ignoreSignals = false;
    scheduleRetry();
  }
}

void JttyNetBeacon::onLoginTimeout()
{
  if (!shouldRun() || !m_socket || m_socket->state() != QAbstractSocket::ConnectedState) return;
  if (!m_loggedIn) markLoggedIn();
}

void JttyNetBeacon::onRetryTimeout()
{
  if (shouldRun()) connectNextServer();
}

void JttyNetBeacon::sendLogin()
{
  const QString call = m_config.callsign.trimmed();
  const QString pass = m_config.sendEnabled ? aprsPasscode(call) : QStringLiteral("-1");
  writeLine(QString("user %1 pass %2 vers JTTYUnicode 1.0").arg(call, pass));
}

void JttyNetBeacon::sendFilter()
{
  writeLine(QString("#filter s/|/| r/%1/%2/%3")
                .arg(m_config.lat, 0, 'f', 5)
                .arg(m_config.lon, 0, 'f', 5)
                .arg(m_config.radiusKm));
}

void JttyNetBeacon::markLoggedIn()
{
  if (m_loggedIn) return;
  m_loggedIn = true;
  if (m_loginTimer) m_loginTimer->stop();
  if (m_config.receiveEnabled && !m_filterSent) {
    sendFilter();
    m_filterSent = true;
  }
  sendPendingIfReady();
}

bool JttyNetBeacon::writeLine(const QString &line)
{
  if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState) return false;
  const QByteArray data = line.toLatin1() + "\r\n";
  const qint64 n = m_socket->write(data);
  if (n != data.size()) return false;
  m_socket->flush();
  return true;
}

void JttyNetBeacon::sendPendingIfReady()
{
  if (!m_pendingSend || !m_loggedIn || !m_config.sendEnabled) return;
  sendPendingBeacon();
}

void JttyNetBeacon::sendPendingBeacon()
{
  m_pendingSend = false;
  const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
  const QString line = buildAprsPacket(m_config, nowUtc);
  if (line.isEmpty()) return;
  if (!writeLine(line)) {
    m_pendingSend = true;
    return;
  }
  emit beaconSent(nowUtc, m_config.freqKhz, m_config.hasOffset, m_config.offsetHz,
                  m_config.callsign.trimmed());
}

void JttyNetBeacon::sendBeaconNow()
{
  if (!shouldRun() || !m_config.sendEnabled) return;
  if (!m_loggedIn) {
    m_pendingSend = true;
    return;
  }
  sendPendingBeacon();
}

void JttyNetBeacon::onDisconnected()
{
  if (m_ignoreSignals) return;
  m_loggedIn = false;
  m_filterSent = false;
  if (m_loginTimer) m_loginTimer->stop();
  if (shouldRun()) scheduleRetry();
}

void JttyNetBeacon::onSocketError(QAbstractSocket::SocketError)
{
  if (m_ignoreSignals) return;
  if (shouldRun()) scheduleRetry();
}

void JttyNetBeacon::onReadyRead()
{
  if (!m_socket) return;
  m_rxBuffer.append(m_socket->readAll());
  while (true) {
    const int nl = m_rxBuffer.indexOf('\n');
    if (nl < 0) break;
    QByteArray raw = m_rxBuffer.left(nl);
    m_rxBuffer.remove(0, nl + 1);
    if (raw.endsWith('\r')) raw.chop(1);
    if (raw.isEmpty()) continue;
    const QString line = QString::fromLatin1(raw);
    if (line.startsWith('#')) {
      if (line.mid(1).trimmed().startsWith(QStringLiteral("logresp"), Qt::CaseInsensitive)) {
        markLoggedIn();
      }
      continue;
    }
    processLine(line);
  }
}

void JttyNetBeacon::processLine(const QString &line)
{
  const int gt = line.indexOf('>');
  if (gt <= 0) return;
  const int colon = line.indexOf(':', gt + 1);
  if (colon < 0) return;
  const QString source = line.left(gt).trimmed();
  const QString body = line.mid(colon + 1);
  if (body.size() < 27 || body.at(0) != '/') return;
  const QString ts = body.mid(1, 7);
  const QString pos = body.mid(8, 18);
  if (pos.size() != 18 || pos.at(8) != '/') return;
  const QString rest = body.mid(26);
  if (rest.isEmpty() || rest.at(0) != '|') return;
  const QString comment = rest.mid(1);
  int freqKhz = 0, offsetHz = 0;
  bool hasOffset = false;
  if (!parseNetComment(comment, freqKhz, hasOffset, offsetHz)) return;
  double lat = 0.0, lon = 0.0;
  if (!parseAprsPosition(pos, lat, lon)) return;
  QDateTime when;
  if (!parseAprsTime(ts, when)) return;
  const QDateTime now = QDateTime::currentDateTimeUtc();
  if (now.toSecsSinceEpoch() - when.toSecsSinceEpoch() >
      qint64(m_config.timeFilterMin) * 60) {
    return;
  }
  const double dist = haversineKm(m_config.lat, m_config.lon, lat, lon);
  if (dist > m_config.radiusKm) return;
  const QDateTime displayWhen = when.addSecs(QDateTime::currentDateTimeUtc().time().second());
  emit beaconReceived(source, displayWhen, freqKhz, hasOffset, offsetHz, qRound(dist));
}
