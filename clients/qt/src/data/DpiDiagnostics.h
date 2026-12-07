#pragma once

#include "DpiSqlText.h"
#include "SessionTypes.h"
#include <algorithm>
#include <array>
#include <limits>
#include <vector>

namespace reid::data {

inline QString diagnosticHandleName(sdint2 handleType) {
    switch (handleType) {
    case DSQL_HANDLE_ENV: return QStringLiteral("ENV");
    case DSQL_HANDLE_DBC: return QStringLiteral("DBC");
    case DSQL_HANDLE_STMT: return QStringLiteral("STMT");
    default: return QString::number(handleType);
    }
}

inline SessionError readDpiDiagnostic(sdint2 handleType, dhandle handle, QString category,
        QString recovery, DPIRETURN returnCode = DSQL_ERROR) {
    if (handleType == DSQL_HANDLE_STMT) {
        const QString encodingError = reid::data::takeSqlEncodingError(handle);
        if (!encodingError.isEmpty()) {
            return {QStringLiteral("Encoding"), 0, encodingError,
                QStringLiteral("在连接高级设置中选择 UTF-8，重新连接后再执行。")};
        }
    }
    SessionError error;
    error.category = std::move(category);
    error.recovery = std::move(recovery);
    QStringList messages;
    DPIRETURN diagnosticReturn = DSQL_NO_DATA;
    int diagnosticRecords = 0;
    for (int record = 1; record <= std::numeric_limits<sdint2>::max(); ++record) {
        sdint4 code = 0;
        sdint2 length = 0;
        std::array<char16_t, 2048> message{};
        DPIRETURN result = dpi_get_diag_recW(handleType, handle, static_cast<sdint2>(record), &code,
            reinterpret_cast<sdbyte*>(message.data()),
            static_cast<sdint2>(message.size() * sizeof(char16_t)), &length);
        diagnosticReturn = result;
        if (result == DSQL_NO_DATA) break;
        if (!DSQL_SUCCEEDED(result)) { error.diagnosticsComplete = false; break; }
        ++diagnosticRecords;
        if (record == 1) error.code = code;
        QString text = QString::fromUtf16(message.data(), qBound(0,
            static_cast<int>(length / static_cast<sdint2>(sizeof(char16_t))),
            static_cast<int>(message.size() - 1)));
        if (result == DSQL_SUCCESS_WITH_INFO) {
            // The field API has a slength buffer size, unlike get_diag_rec's sdint2.
            // Grow on truncation instead of silently dropping long root causes.
            for (slength capacity = 8192; capacity <= 16 * 1024 * 1024; capacity *= 2) {
                std::vector<char16_t> full(static_cast<size_t>(capacity / 2), 0);
                slength actual = 0;
                result = dpi_get_diag_fieldW(handleType, handle, static_cast<sdint2>(record),
                    DSQL_DIAG_MESSAGE_TEXT, full.data(), capacity, &actual);
                if (DSQL_SUCCEEDED(result)) {
                    const auto end = std::find(full.cbegin(), full.cend(), char16_t(0));
                    text = QString::fromUtf16(full.data(), static_cast<qsizetype>(end - full.cbegin()));
                }
                if (result != DSQL_SUCCESS_WITH_INFO) break;
            }
            if (result != DSQL_SUCCESS) error.diagnosticsComplete = false;
        }
        SessionDiagnosticRecord detail{code, text};
        if (handleType == DSQL_HANDLE_STMT) {
            slength row = 0;
            slength column = 0;
            if (DSQL_SUCCEEDED(dpi_get_diag_field(handleType, handle, record,
                    DSQL_DIAG_ROW_NUMBER, &row, sizeof(row), nullptr)) && row > 0)
                detail.row = row;
            if (DSQL_SUCCEEDED(dpi_get_diag_field(handleType, handle, record,
                    DSQL_DIAG_COLUMN_NUMBER, &column, sizeof(column), nullptr))
                    && column > 0 && column <= std::numeric_limits<int>::max())
                detail.column = static_cast<int>(column);
        }
        error.diagnostics.append(detail);
        if (detail.row > 0 || detail.column > 0) {
            error.technical += QStringLiteral("; diag[%1] row=%2 column=%3")
                .arg(record).arg(detail.row).arg(detail.column);
        }
        if (!text.isEmpty()) {
            messages.push_back(text.trimmed());
        }
        if (record == std::numeric_limits<sdint2>::max()) error.diagnosticsComplete = false;
    }
    error.message = messages.isEmpty()
        ? QStringLiteral("DPI 未返回详细错误信息。")
        : messages.join(QLatin1Char('\n'));
    error.technical = QStringLiteral(
        "dpiReturn=%1; handle=%2; diagnosticReturn=%3; diagnosticRecords=%4")
        .arg(static_cast<int>(returnCode))
        .arg(diagnosticHandleName(handleType))
        .arg(static_cast<int>(diagnosticReturn))
        .arg(diagnosticRecords) + error.technical;
    return error;
}

} // namespace reid::data
