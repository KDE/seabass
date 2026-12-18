// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>

class QAudioOutput;
class QMediaPlayer;

namespace seabass::infrastructure::audio
{

// #374: a QAudioOutput stays on the device that was the default when it
// was made. A Bluetooth speaker connected later becomes the system's
// default output and the player goes on playing on the old one; with Qt's
// PipeWire backend the stream cannot even be moved by hand (it is marked
// node.dont-reconnect). This moves the output to the default device each
// time that changes. The player keeps its position and goes on playing.
//
// The only output can also go and come back as the same device (a speaker
// switched off and on). What Qt played on is gone then, and setDevice()
// does nothing for a device it already has, so the player is given its
// output anew.
class DefaultOutputFollower : public QObject
{
public:
    // The player with the output it plays on already set.
    explicit DefaultOutputFollower(QMediaPlayer *player, QObject *parent = nullptr);

private:
    void follow();

    QMediaPlayer *m_player;
    QAudioOutput *m_output;
    bool m_outputWasLost = false;
};

}  // namespace seabass::infrastructure::audio
