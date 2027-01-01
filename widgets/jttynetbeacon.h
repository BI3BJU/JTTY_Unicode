#ifndef JTTYNETBEACON_H
#define JTTYNETBEACON_H

#include <QObject>
#include <QDateTime>
#include <QAbstractSocket>
#include <QByteArray>

class QTcpSocket;
class QTimer;

class JttyNetBeacon : public QObject
{
  Q_OBJECT
public:
  struct Config
  {
    QString callsign;
    bool sendEnabled = false;
    bool receiveEnabled = false;
    int freqKhz = 14090;
    bool hasOffset = true;
    int offsetHz = 1500;
    bool hasPosition = false;
    double lat = 0.0;
    double lon = 0.0;
    int radiusKm = 20000;
    int timeFilterMin = 16;
  };

  explicit JttyNetBeacon(QObject *parent = nullptr);

  void setPanelActive(bool active);
  void setConfig(const Config &cfg);
  void sendBeaconNow();

signals:
  void beaconReceived(const QString &source, const QDateTime &whenUtc,
                      int freqKhz, bool hasOffset, int offsetHz, int distanceKm);
  void beaconSent(const QDateTime &whenUtc, int freqKhz, bool hasOffset,
                  int offsetHz, const QString &source);

private slots:
  void onConnected();
  void onReadyRead();
  void onDisconnected();
  void onSocketError(QAbstractSocket::SocketError error);
  void onConnectTimeout();
  void onLoginTimeout();
  void onRetryTimeout();

private:
  bool shouldRun() const;
  void connectNextServer();
  void stopConnection();
  void scheduleRetry();
  void sendLogin();
  void sendFilter();
  void markLoggedIn();
  void sendPendingBeacon();
  void sendPendingIfReady();
  bool writeLine(const QString &line);
  void processLine(const QString &line);

  QTcpSocket *m_socket = nullptr;
  QTimer *m_retryTimer = nullptr;
  QTimer *m_connectTimer = nullptr;
  QTimer *m_loginTimer = nullptr;
  Config m_config;
  bool m_panelActive = false;
  bool m_loggedIn = false;
  bool m_filterSent = false;
  bool m_pendingSend = false;
  bool m_ignoreSignals = false;
  int m_serverIndex = 0;
  QByteArray m_rxBuffer;
};

#endif
