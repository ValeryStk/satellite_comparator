import geopandas as gpd
from shapely.geometry import Polygon

# 1. Задаем список участков: название и список координат (Долгота / lon, Широта / lat)
polygons_data = [
    {
        'name': 'Baza',
        'coords': [
            (27.933,52.7238) ,
            (27.9428,52.7244),
            (27.9432,52.7197),
            (27.9335,52.7189)
        ]
    },
    {
        'name': 'Field_1',
        'coords': [
            (27.931,52.7419),
            (27.9318,52.7364),
            (27.9412,52.7354),
            (27.9399,52.7302),
            (27.9267,52.7337)
        ]
    }
]

# 2. Формируем списки атрибутов и геометрий
names = [item['name'] for item in polygons_data]
geometries = [Polygon(item['coords']) for item in polygons_data]

# 3. Создаем GeoDataFrame в WGS 84 (EPSG:4326) и сохраняем в Shapefile
gdf = gpd.GeoDataFrame(
    {'name': names},
    geometry=geometries,
    crs="EPSG:4326"
)

gdf.to_file("sentinel_polygons.shp", encoding='utf-8')
print(f"Готово! В файл sentinel_polygons.shp сохранено полигонов: {len(gdf)}")
