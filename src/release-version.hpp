/*
Autopilot
Copyright (C) 2026 Necrotic

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include <QRegularExpression>
#include <QString>
#include <QVersionNumber>

/*
 * A release version as tagged on GitHub: "v3.1.0", or a pre-release such as
 * "v3.1.0-beta1" or "v3.1.0-rc2". Pre-releases of a version come before the
 * version itself, and betas before release candidates:
 * 3.1.0-beta1 < 3.1.0-rc1 < 3.1.0-rc2 < 3.1.0 < 3.1.1-rc1.
 */
struct ReleaseVersion {
	enum Stage { Beta, ReleaseCandidate, Stable };

	QVersionNumber number;
	Stage stage = Stable;
	int build = 0; /* The 2 in rc2. */

	static ReleaseVersion parse(const QString &text)
	{
		static const QRegularExpression pattern(QStringLiteral("^v?(\\d+\\.\\d+\\.\\d+)(?:-(beta|rc)(\\d*))?$"),
							QRegularExpression::CaseInsensitiveOption);
		ReleaseVersion version;
		const QRegularExpressionMatch match = pattern.match(text.trimmed());
		if (!match.hasMatch())
			return version;
		version.number = QVersionNumber::fromString(match.captured(1));
		const QString label = match.captured(2).toLower();
		if (!label.isEmpty()) {
			version.stage = label == QStringLiteral("beta") ? Beta : ReleaseCandidate;
			version.build = match.captured(3).toInt();
		}
		return version;
	}

	bool isNull() const { return number.isNull(); }
	bool isPrerelease() const { return stage != Stable; }

	/* "3.1.0" or "3.1.0-rc2" */
	QString toString() const
	{
		QString text = number.toString();
		if (isPrerelease()) {
			text += stage == Beta ? QStringLiteral("-beta") : QStringLiteral("-rc");
			if (build > 0)
				text += QString::number(build);
		}
		return text;
	}

	friend bool operator<(const ReleaseVersion &a, const ReleaseVersion &b)
	{
		if (a.number != b.number)
			return a.number < b.number;
		if (a.stage != b.stage)
			return a.stage < b.stage;
		return a.build < b.build;
	}
	friend bool operator>(const ReleaseVersion &a, const ReleaseVersion &b) { return b < a; }
};
