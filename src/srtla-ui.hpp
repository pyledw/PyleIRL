#pragma once

#include <QDockWidget>
#include <QLabel>
#include <QTimer>
#include <QTreeWidget>
#include <QMap>
#include <QSplitter>
#include <QSettings>
#include <QElapsedTimer>

#include <obs-frontend-api.h>

class SrtlaStatusWidget : public QWidget {
	Q_OBJECT

public:
	SrtlaStatusWidget(QWidget *parent = nullptr);
	~SrtlaStatusWidget();

protected:
	void resizeEvent(QResizeEvent *event) override;
	void applyResponsiveLayout(int width);
	bool isCompact = false;
	bool isUltraCompact = false;
	bool lastIsListening = false;
	int lastGroups = 0;
	int lastConnections = 0;
	double lastTotalBitrateKbps = 0.0;

private slots:
	void updateStatus();
	void onSplitterMoved(int pos, int index);

private:
	QLabel *metricsLabel;
	class QTableWidget *receiversTable;
	QTreeWidget *treeWidget;
	QSplitter *splitter;
	QTimer *updateTimer;

	QMap<QString, uint64_t> previousBytes;
	QMap<QString, double> smoothedKbps;

private slots:
	void openLogFolder();
};

#include <QDialog>
#include <QLineEdit>
#include <QComboBox>
#include <QSpinBox>

class SrtlaReverseProxyDialog : public QDialog {
	Q_OBJECT

public:
	SrtlaReverseProxyDialog(QWidget *parent = nullptr);

private slots:
	void saveSettings();

private:
	QComboBox *enableProxy;
	QLineEdit *serverAddress;
	QSpinBox *serverPort;
	QLineEdit *authToken;
	QLineEdit *forwardPorts;
};

#include <QTableWidget>
#include <QVector>

// Removed AutoSwitchRule since it's now simple Primary/Failover logic

struct SourceVisibilityRule {
	int minKbps;
	int maxKbps; // 0 means unlimited
	QString trackerSource;
	QString sourceName;
};

struct VolumeVisibilityRule {
	QString audioSource;
	int minDb;
	int maxDb;
	QString targetSource;
};

struct MonitoredAudioSource {
	obs_volmeter_t *volmeter = nullptr;
	obs_weak_source_t *weak_source = nullptr;
	float lastDb = -100.0f;
	uint64_t lastUpdateTime = 0;
};

class QListWidget;

class SrtlaAutoSwitchDialog : public QDialog {
	Q_OBJECT

public:
	SrtlaAutoSwitchDialog(QWidget *parent = nullptr);

private slots:
	void saveSettings();
	void addNewVisibilityRule();
	void addNewVolumeRule();

private:
	QComboBox *enableAutoSwitch;
	QComboBox *primaryReceiverBox;
	QComboBox *backupReceiverBox;
	QComboBox *backupSceneBox;
	QSpinBox *switchDelay;
	QSpinBox *returnDelay;
	QComboBox *failoverSceneBox;
	QListWidget *noFailoverList;

	QComboBox *enableVisSwitch;
	QSpinBox *visSwitchDelay;
	QTableWidget *visibilityRulesTable;

	QComboBox *enableVolSwitch;
	QSpinBox *volSwitchDelay;
	QTableWidget *volumeRulesTable;

	QStringList availableScenes;
	QStringList availableReceivers;
	QStringList availableSources;
	QStringList availableAudioSources;
	void addVisibilityRuleRow(int minKbps, int maxKbps, const QString &trackerSource, const QString &sourceName);
	void addVolumeRuleRow(const QString &audioSource, int minDb, int maxDb, const QString &targetSource);
};

class SrtlaAutoSwitcher : public QObject {
	Q_OBJECT

public:
	static SrtlaAutoSwitcher &instance()
	{
		static SrtlaAutoSwitcher inst;
		return inst;
	}

	void start();
	void stop();
	void reloadRules();
	QJsonObject getAudioLevels();

	int getActivePrimaryPort() const { return activePrimaryPort; }
	QString getActivePrimaryKey() const { return activePrimaryKey; }
	QString getActivePrimarySource() const { return activePrimarySource; }

private slots:
	void checkBitrate();

private:
	SrtlaAutoSwitcher(QObject *parent = nullptr);
	~SrtlaAutoSwitcher();

	QTimer *timer;
	QElapsedTimer bitrateClock;
	QMap<QString, uint64_t> previousBytes;
	QMap<QString, uint64_t> receiverPrevTotalBytes;
	QMap<QString, double> smoothedKbps;
	QMap<QString, int> networkDeadDurationMs;

	QString primaryScene;
	QString preferredPrimaryReceiver;
	QString preferredBackupReceiver;
	QString backupScene;
	QString failoverScene;
	QVector<SourceVisibilityRule> visibilityRules;
	QVector<VolumeVisibilityRule> volumeRules;

	int activePrimaryPort;
	QString activePrimaryKey;
	QString activePrimarySource;

	QSet<QString> noFailoverScenes;
	bool isCurrentlyFailover;
	bool isCurrentlyOnBackupScene = false;
	int matchDurationCounter;
	int recoveryDurationCounter;
	int returnDelay;

	QSet<int> currentMatchedVisRules;
	QSet<int> currentlyAppliedVisRules;
	int visMatchDurationCounter;

	QMap<QString, MonitoredAudioSource *> monitoredAudioSources;
	QSet<int> currentMatchedVolRules;
	QSet<int> currentlyAppliedVolRules;
	int volMatchDurationCounter;

	QString originalSceneName;
	bool frontendCallbackRegistered = false;

	void loadRules();
	void updateMonitoredAudioSources();
	void clearMonitoredAudioSources();

	static void handleFrontendEvent(enum obs_frontend_event event, void *private_data);
	static void volmeterCallback(void *param, const float magnitude[MAX_AUDIO_CHANNELS],
				     const float peak[MAX_AUDIO_CHANNELS],
				     const float input_peak[MAX_AUDIO_CHANNELS]);
};

class SrtlaWebInterfaceDialog : public QDialog {
	Q_OBJECT

public:
	SrtlaWebInterfaceDialog(QWidget *parent = nullptr);

private slots:
	void saveSettings();

private:
	QComboBox *enableWeb;
	QSpinBox *webPort;
	class QLineEdit *accessPassword;
};

class SrtlaAboutDialog : public QDialog {
	Q_OBJECT

public:
	SrtlaAboutDialog(QWidget *parent = nullptr);
};

class QCheckBox;

class SrtlaMultistreamDialog : public QDialog {
	Q_OBJECT

public:
	SrtlaMultistreamDialog(QWidget *parent = nullptr);

private slots:
	void saveSettings();
	void addTarget();
	void editTarget();
	void deleteTarget();
	void reloadList();

private:
	QCheckBox *syncWithObsCheck;

	class QTableWidget *targetsTable;
};

class SrtlaMultistreamDock : public QWidget {
	Q_OBJECT

public:
	SrtlaMultistreamDock(QWidget *parent = nullptr);

private slots:
	void updateList();
	void startTarget();
	void stopTarget();

private:
	class QTableWidget *statusTable;
	QLabel *summaryLabel = nullptr;
	QTimer *metricsTimer = nullptr;
	QMap<QString, uint64_t> prevBytesMap;
	bool isCompact = false;
	bool isUltraCompact = false;
	class QPushButton *startAllBtn = nullptr;
	class QPushButton *stopAllBtn = nullptr;
	class QPushButton *configBtn = nullptr;

protected:
	void resizeEvent(QResizeEvent *event) override;
	void applyResponsiveLayout(int width);
	void updateMetrics();
};
