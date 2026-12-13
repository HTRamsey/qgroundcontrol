#include "SetHomeTest.h"

#include <QtCore/QDateTime>
#include <QtCore/QScopeGuard>
#include <QtPositioning/QGeoCoordinate>
#include <QtPositioning/QGeoPositionInfo>
#include <QtTest/QSignalSpy>

#include "BaseClasses/TerrainTest.h"
#include "FlyViewSettings.h"
#include "GPSManager.h"
#include "MockLink.h"
#include "PositionManager.h"
#include "SettingsManager.h"
#include "Support/GPSTestHelpers.h"
#include "Vehicle.h"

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
    } else if (commandInt) {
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

UT_REGISTER_TEST(SetHomeTest, TestLabel::Integration, TestLabel::Vehicle)
