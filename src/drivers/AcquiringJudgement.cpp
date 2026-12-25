#include "../core/pch.h"
#include "AcquiringJudgement.h"
#include "AcquiringFields.h"
#include "../platform/MoneyFormat.h"

namespace {
std::string Money(long long kopecks) { return MoneyToString(static_cast<double>(kopecks) / 100.0); }
}

std::string AcquiringAmountsText(const AcquiringJudgement& judgement) {
    // Рівна сума серед незбігів - лише часткове схвалення (0010): «100.50 замість 100.50» касиру нічого не пояснило б.
    if (judgement.amount && judgement.amount == judgement.requested)
        return Money(*judgement.amount) + " (банк повідомив про часткове схвалення, хоч назвав повну суму)";
    return (judgement.amount ? Money(*judgement.amount)
            : judgement.amountText.empty() ? std::string("не названу терміналом суму")
                                           : "нерозпізнану суму («" + judgement.amountText + "»)")
        + " замість " + (judgement.requested ? Money(*judgement.requested) : std::string("запитаної"));
}

std::string AcquiringReceiptText(const std::string& invoiceNumber) {
    const std::string shown = AcquiringPrintable(invoiceNumber);
    return shown.empty() ? std::string("номера чека немає") : "чек " + shown;
}

bool AcquiringChargedOtherAmount(const AcquiringReply& reply) {
    return reply.judgement.otherAmountConfirmed;
}
