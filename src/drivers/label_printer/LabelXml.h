#pragma once
#include <map>
#include <string>
#include "LabelModel.h"

namespace labelprinter {

// Адаптер XML-контрактів БПО «Принтер этикеток» -> типізована LabelModel.
// ParseLabelsTable: <Data><Formatting.../><Labels><Label><Record/></Label></Labels></Data>
//   (розд. 3.7 контракту). Formatting присутнє лише при PackageStatus="first".
// ParseConnectionParameters: <Parameters><Parameter Name="..." Value="..."/></Parameters> (§8/§10).
// Невідомі параметри/атрибути ігноруються (вимога БПО).
// Value-семантика: відсутній атрибут Value != порожній рядок -> std::optional без значення.
class LabelXml {
public:
    /// err від ParseLabelsTable і ParseConnectionParameters може мати позначки чужого тексту (ServiceTools::Foreign):
    /// у приймачі йде як є, в інше місце - через SplitForeign(...).clean.
    static bool ParseLabelsTable(const std::string& xml, LabelBatch& out, std::string& err);
    static bool ParseConnectionParameters(const std::string& xml, DeviceProfile& out, std::string& err);

    /// Ті самі параметри, але вже розібрані підсистемою БПО в мапу: контракт кличе
    /// УстановитьПараметр по одному, а не подає XML-пакет. ParseConnectionParameters
    /// зводиться до XML→мапа + цей виклик, тож семантика параметрів — в ОДНОМУ місці.
    /// Невідомі параметри ігноруються (вимога БПО); порожня мапа -> дефолти профілю.
    static bool ProfileFromParameters(const std::map<std::string, std::string>& params,
                                      DeviceProfile& out, std::string& err);
};

} // namespace labelprinter
