#include "SetHomeTest.h"

#include <QtCore/QDateTime>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QSignalBlocker>
#include <QtPositioning/QGeoCoordinate>
#include <QtPositioning/QGeoPositionInfo>
#include <QtTest/QSignalSpy>

#include "BaseClasses/TerrainTest.h"
#include "Fixtures/RAIIFixtures.h"
#include "FlyViewSettings.h"
#include "GPSManager.h"
#include "ManualScheduler.h"
#include "MockLink.h"
#include "PositionManager.h"
#include "SettingsManager.h"
#include "Support/GPSTestHelpers.h"
#include "Vehicle.h"

namespace {

enum class HomeUpdateCancellation
{
    Expire,
    Disable,
    ManualHome,
};

}  // namespace

void SetHomeTest::_verifySetHomeCommandInt(const QGeoCoordinate& coord, double amslAltitude)
{
    QVERIFY_TRUE_WAIT(mockLink()->receivedMavCommandCount(MAV_CMD_DO_SET_HOME) >= 1, TestTimeout::longMs());

    mavlink_message_t message{};
    QVERIFY(mockLink()->lastReceivedMavlinkMessage(MAVLINK_MSG_ID_COMMAND_INT, message));
    mavlink_command_int_t command{};
    mavlink_msg_command_int_decode(&message, &command);
    QCOMPARE(command.command, static_cast<uint16_t>(MAV_CMD_DO_SET_HOME));
    QCOMPARE(command.frame, static_cast<uint8_t>(MAV_FRAME_GLOBAL));
    QCOMPARE(command.param1, 0.0f);  // use the location in the command, not the current position
    QVERIFY(qIsNaN(command.param4));
    QCOMPARE(command.x, static_cast<int32_t>(coord.latitude() * 1e7));
    QCOMPARE(command.y, static_cast<int32_t>(coord.longitude() * 1e7));
    QCOMPARE(command.z, static_cast<float>(amslAltitude));
}

void SetHomeTest::_setHomeHereSendsCommandInt()
{
    _connectMockLink();
    QVERIFY(vehicle());

    // Unit tests serve synthetic terrain, so the home altitude is the region's known elevation
    const QGeoCoordinate homeCoord = UnitTestTerrainData::flat10Region.center();

    mockLink()->clearReceivedMavCommandCounts();
    vehicle()->doSetHome(homeCoord);
    _verifySetHomeCommandInt(homeCoord, UnitTestTerrainData::Flat10Region::amslElevation);
}

void SetHomeTest::_gcsPositionUpdate_data()
{
    QTest::addColumn<bool>("commandInt");
    QTest::addColumn<GPSAltitudeDatum>("datum");
    QTest::addColumn<double>("gcsAltitude");
    QTest::addColumn<double>("verticalAccuracy");
    QTest::addColumn<bool>("hasHome");
    QTest::addColumn<double>("expectedAltitude");
    using Datum = GPSAltitudeDatum;
    for (const bool commandInt : {true, false}) {
        const char* format = commandInt ? "int" : "long";
        QTest::addRow("%s-msl", format) << commandInt << Datum::MeanSeaLevel << 525.0 << 1.0 << true << 525.0;
        QTest::addRow("%s-below-sea-level-without-home", format) << commandInt << Datum::MeanSeaLevel << -17.5 << 1.0 << false << -17.5;
        QTest::addRow("%s-ellipsoid", format) << commandInt << Datum::Ellipsoid << 525.0 << 1.0 << true << 500.0;
        QTest::addRow("%s-unknown-datum", format) << commandInt << Datum::Unknown << 525.0 << 1.0 << true << 500.0;
        QTest::addRow("%s-inaccurate", format) << commandInt << Datum::MeanSeaLevel << 525.0 << 11.0 << true << 500.0;
        QTest::addRow("%s-horizontal-only", format) << commandInt << Datum::MeanSeaLevel << qQNaN() << qQNaN() << true << 500.0;
        QTest::addRow("%s-ellipsoid-without-home", format) << commandInt << Datum::Ellipsoid << 525.0 << 1.0 << false << qQNaN();
        QTest::addRow("%s-no-altitude-or-home", format) << commandInt << Datum::MeanSeaLevel << qQNaN() << qQNaN() << false << qQNaN();
    }
}

void SetHomeTest::_gcsPositionUpdate()
{
    QFETCH(bool, commandInt);
    QFETCH(GPSAltitudeDatum, datum);
    QFETCH(double, gcsAltitude);
    QFETCH(double, verticalAccuracy);
    QFETCH(bool, hasHome);
    QFETCH(double, expectedAltitude);
    if (commandInt) {
        _connectMockLink();
    } else {
        // Skip capability negotiation so the vehicle does not advertise COMMAND_INT.
        _connectMockLinkNoInitialConnectSequence();
    }
    QVERIFY(vehicle());
    QCOMPARE(bool(vehicle()->capabilityBits() & MAV_PROTOCOL_CAPABILITY_COMMAND_INT), commandInt);
    QVERIFY_TRUE_WAIT(vehicle()->coordinate().isValid(), TestTimeout::mediumMs());

    Fact* const updateHomePosition = SettingsManager::instance()->flyViewSettings()->updateHomePosition();
    auto* const positioning = GPSManager::instance()->positionManager();
    GPSTest::PositionSource source;
    const QVariant savedUpdateHomePosition = updateHomePosition->rawValue();
    const auto savedConfiguration = positioning->configuration();
    const auto restore = qScopeGuard([&]() {
        updateHomePosition->setRawValue(savedUpdateHomePosition);
        positioning->setInternalPositionSource(nullptr, PositionManager::SourceStatus::NoSource);
        positioning->setConfiguration(savedConfiguration);
    });
    updateHomePosition->setRawValue(true);
    positioning->setConfiguration({.sourceMode = PositionManager::SourceMode::InternalOnly});
    positioning->setInternalPositionSource(&source, PositionManager::SourceStatus::WaitingForFix, false, datum);

    QGeoCoordinate home = hasHome ? QGeoCoordinate(47, 8, 500) : QGeoCoordinate();
    vehicle()->_setHomePosition(home);
    const QGeoCoordinate gcsCoord(47.3977419, 8.5455938, gcsAltitude);
    QGeoPositionInfo fix(gcsCoord, QDateTime::currentDateTimeUtc());
    fix.setAttribute(QGeoPositionInfo::HorizontalAccuracy, 1);
    if (qIsFinite(verticalAccuracy)) {
        fix.setAttribute(QGeoPositionInfo::VerticalAccuracy, verticalAccuracy);
    }
    mockLink()->clearReceivedMavCommandCounts();
    QSignalSpy sent(vehicle(), &Vehicle::messagesSentChanged);
    source.publish(fix);
    QVERIFY(positioning->gcsPosition().isValid());
    if (qIsNaN(expectedAltitude)) {
        QVERIFY(sent.isEmpty());
        // The stationary GCS has no new coordinate to trigger the update when the first home arrives.
        home = QGeoCoordinate(47, 8, 500);
        vehicle()->_setHomePosition(home);
        QCOMPARE(sent.size(), 1);
        expectedAltitude = home.altitude();
    }
    if (commandInt) {
        _verifySetHomeCommandInt(gcsCoord, expectedAltitude);
    } else {
        QVERIFY_TRUE_WAIT(mockLink()->receivedMavCommandCount(MAV_CMD_DO_SET_HOME) == 1, TestTimeout::mediumMs());
        mavlink_message_t message{};
        QVERIFY(mockLink()->lastReceivedMavlinkMessage(MAVLINK_MSG_ID_COMMAND_LONG, message));
        mavlink_command_long_t command{};
        mavlink_msg_command_long_decode(&message, &command);
        QCOMPARE(command.command, static_cast<uint16_t>(MAV_CMD_DO_SET_HOME));
        QCOMPARE(command.param1, 0.0f);
        QVERIFY(qIsNaN(command.param4));
        QCOMPARE(command.param5, static_cast<float>(gcsCoord.latitude()));
        QCOMPARE(command.param6, static_cast<float>(gcsCoord.longitude()));
        QCOMPARE(command.param7, static_cast<float>(expectedAltitude));
    }
}

void SetHomeTest::_gcsFixBeforeVehicle_data()
{
    QTest::addColumn<double>("gcsAltitude");
    QTest::addColumn<bool>("versionLost");
    QTest::newRow("home-altitude") << qQNaN() << false;
    QTest::newRow("msl") << 525.0 << false;
    QTest::newRow("home-before-version-timeout") << qQNaN() << true;
}

void SetHomeTest::_gcsFixBeforeVehicle()
{
    QFETCH(double, gcsAltitude);
    QFETCH(bool, versionLost);
    TestFixtures::SettingsFixture settings;
    settings.setFactValue(SettingsManager::instance()->flyViewSettings()->updateHomePosition(), true);
    auto* const positioning = GPSManager::instance()->positionManager();
    GPSTest::PositionSource source;
    positioning->setInternalPositionSource(&source, PositionManager::SourceStatus::WaitingForFix, false, GPSAltitudeDatum::MeanSeaLevel);
    const auto restore = qScopeGuard([positioning] { positioning->setInternalPositionSource(nullptr, PositionManager::SourceStatus::NoSource); });
    QGeoPositionInfo fix(QGeoCoordinate(47.3977419, 8.5455938, gcsAltitude), QDateTime::currentDateTimeUtc());
    fix.setAttribute(QGeoPositionInfo::HorizontalAccuracy, 1);
    if (qIsFinite(gcsAltitude)) {
        fix.setAttribute(QGeoPositionInfo::VerticalAccuracy, 1);
    }
    source.publish(fix);

    // Withhold the version so position and home arrive before PX4's assumed capabilities.
    if (versionLost) {
        expectLogMessage("Utilities.StateMachine.RetryableRequestMessageState", QtWarningMsg, QRegularExpression("Max retries exhausted"));
    }
    _connectMockLink(MAV_AUTOPILOT_PX4, versionLost ? MockConfiguration::FailInitialConnectRequestMessageAutopilotVersionLost : MockConfiguration::FailNone);
    QVERIFY(vehicle());
    if (versionLost) {
        verifyExpectedLogMessage();
    }
    QVERIFY(vehicle()->capabilitiesKnown());
    QVERIFY(vehicle()->capabilityBits() & MAV_PROTOCOL_CAPABILITY_COMMAND_INT);
    QVERIFY_TRUE_WAIT(qIsFinite(vehicle()->homePosition().altitude()), TestTimeout::mediumMs());
    _verifySetHomeCommandInt(fix.coordinate(), qIsFinite(gcsAltitude) ? gcsAltitude : vehicle()->homePosition().altitude());
    QCOMPARE(mockLink()->receivedMavCommandCount(MAV_CMD_DO_SET_HOME), 1);
}

void SetHomeTest::_earlyHomeCommand_data()
{
    QTest::addColumn<int>("result");
    QTest::addColumn<bool>("homeBeforeAck");
    QTest::addColumn<bool>("retry");
    QTest::newRow("failed-before-origin") << int(MAV_RESULT_FAILED) << false << true;
    QTest::newRow("home-and-new-fix-before-rejection") << int(MAV_RESULT_TEMPORARILY_REJECTED) << true << true;
    QTest::newRow("accepted") << int(MAV_RESULT_ACCEPTED) << false << false;
    QTest::newRow("home-and-new-fix-before-acceptance") << int(MAV_RESULT_ACCEPTED) << true << false;
    QTest::newRow("denied") << int(MAV_RESULT_DENIED) << false << false;
}

void SetHomeTest::_earlyHomeCommand()
{
    QFETCH(int, result);
    QFETCH(bool, homeBeforeAck);
    QFETCH(bool, retry);
    _connectMockLink();
    QVERIFY(vehicle());
    QVERIFY_TRUE_WAIT(vehicle()->coordinate().isValid(), TestTimeout::mediumMs());
    TestFixtures::SettingsFixture settings;
    settings.setFactValue(SettingsManager::instance()->flyViewSettings()->updateHomePosition(), true);
    auto* const positioning = GPSManager::instance()->positionManager();
    GPSTest::PositionSource source;
    positioning->setInternalPositionSource(&source, PositionManager::SourceStatus::WaitingForFix, false, GPSAltitudeDatum::MeanSeaLevel);
    const auto restore = qScopeGuard([positioning] { positioning->setInternalPositionSource(nullptr, PositionManager::SourceStatus::NoSource); });
    QGeoCoordinate noHome;
    vehicle()->_setHomePosition(noHome);
    QGeoPositionInfo fix(QGeoCoordinate(47.1, 8.1, 525), QDateTime::currentDateTimeUtc());
    fix.setAttribute(QGeoPositionInfo::HorizontalAccuracy, 1);
    fix.setAttribute(QGeoPositionInfo::VerticalAccuracy, 1);
    {
        // Suppress MockLink's automatic response so the ACK and home can arrive in either order.
        const QSignalBlocker block(mockLink());
        source.publish(fix);
    }
    QVERIFY(vehicle()->isMavCommandPending(vehicle()->defaultComponentId(), MAV_CMD_DO_SET_HOME));
    QSignalSpy sent(vehicle(), &Vehicle::messagesSentChanged);
    QGeoCoordinate home(47, 8, 500);
    if (homeBeforeAck) {
        vehicle()->_setHomePosition(home);
        // A second fix must not queue a duplicate or lose the latest position for a retry.
        QSignalSpy results(vehicle(), &Vehicle::mavCommandResult);
        fix.setCoordinate(QGeoCoordinate(47.2, 8.2, 530));
        source.publish(fix);
        QCOMPARE(positioning->gcsPosition(), fix.coordinate());
        QVERIFY(results.isEmpty());
    }
    QVERIFY(sent.isEmpty());
    mockLink()->sendUnexpectedCommandAck(MAV_CMD_DO_SET_HOME, static_cast<MAV_RESULT>(result));
    if (!homeBeforeAck) {
        QVERIFY(sent.isEmpty());
        vehicle()->_setHomePosition(home);
    }
    QCOMPARE(sent.size(), retry ? 1 : 0);
    if (retry) {
        _verifySetHomeCommandInt(fix.coordinate(), fix.coordinate().altitude());
        QVERIFY_TRUE_WAIT(!vehicle()->isMavCommandPending(vehicle()->defaultComponentId(), MAV_CMD_DO_SET_HOME), TestTimeout::mediumMs());
    }
    sent.clear();
    home.setAltitude(501);
    vehicle()->_setHomePosition(home);
    QVERIFY(sent.isEmpty());
    if (homeBeforeAck) {
        mockLink()->clearReceivedMavCommandCounts();
        fix.setCoordinate(QGeoCoordinate(47.3, 8.3, 535));
        source.publish(fix);
        _verifySetHomeCommandInt(fix.coordinate(), fix.coordinate().altitude());
        QCOMPARE(mockLink()->receivedMavCommandCount(MAV_CMD_DO_SET_HOME), 1);
    }
}

void SetHomeTest::_cancelDeferredHome_data()
{
    QTest::addColumn<HomeUpdateCancellation>("reason");
    QTest::newRow("expired") << HomeUpdateCancellation::Expire;
    QTest::newRow("disabled-then-enabled") << HomeUpdateCancellation::Disable;
    QTest::newRow("manual-home") << HomeUpdateCancellation::ManualHome;
}

void SetHomeTest::_cancelDeferredHome()
{
    QFETCH(HomeUpdateCancellation, reason);
    _connectMockLink();
    QVERIFY(vehicle());
    QVERIFY_TRUE_WAIT(vehicle()->coordinate().isValid(), TestTimeout::mediumMs());
    TestFixtures::SettingsFixture settings;
    Fact* const enabled = SettingsManager::instance()->flyViewSettings()->updateHomePosition();
    settings.setFactValue(enabled, true);
    ManualScheduler clock;
    GPSSourceHealth receiver(nullptr, &clock);
    auto* const positioning = GPSManager::instance()->positionManager();
    auto registration = positioning->registerReceiver(&receiver);
    QGeoCoordinate home;
    vehicle()->_setHomePosition(home);
    GPSObservation fix;
    fix.monotonicTimestampUs = clock.nowUs();
    fix.position = QGeoPositionInfo(QGeoCoordinate(47.1, 8.1), QDateTime::currentDateTimeUtc());
    fix.position.setAttribute(QGeoPositionInfo::HorizontalAccuracy, 1);
    receiver.updateObservation(fix);
    QVERIFY(positioning->acceptedObservation());
    if (reason == HomeUpdateCancellation::Expire) {
        QVERIFY(clock.advanceBy(GPSSourceHealth::FRESHNESS_TIMEOUT));
    } else if (reason == HomeUpdateCancellation::Disable) {
        enabled->setRawValue(false);
        enabled->setRawValue(true);
    } else {
        const QGeoCoordinate manualHome = UnitTestTerrainData::flat10Region.center();
        vehicle()->doSetHome(manualHome);
        _verifySetHomeCommandInt(manualHome, UnitTestTerrainData::Flat10Region::amslElevation);
        QVERIFY_TRUE_WAIT(!vehicle()->isMavCommandPending(vehicle()->defaultComponentId(), MAV_CMD_DO_SET_HOME), TestTimeout::mediumMs());
    }
    QSignalSpy sent(vehicle(), &Vehicle::messagesSentChanged);
    home = QGeoCoordinate(47, 8, 500);
    vehicle()->_setHomePosition(home);
    QVERIFY(sent.isEmpty());
}

UT_REGISTER_TEST(SetHomeTest, TestLabel::Integration, TestLabel::Vehicle)
